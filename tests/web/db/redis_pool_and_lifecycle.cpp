#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "http_server_fixture.h"
#include "redis_test_harness.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/redis_executor.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "web/db/redis_client_test_support.h"
#include "web/db/redis_peer.h"
#include "worker_task_fixture.h"

namespace redis_client_test {

TEST(Ruvia, redis_client_rejects_zero_port_before_connecting) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment worker(io_context);
    EXPECT_THROW((void)ruvia::redis_client(worker.loop(), {.port_ = 0}), std::invalid_argument);
}

TEST(Ruvia, redis_timeout_config_rejects_non_positive_inputs) {
    using namespace std::chrono_literals;
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    for (const auto field : {&ruvia::redis_config::connect_timeout_, &ruvia::redis_config::command_timeout_, &ruvia::redis_config::acquire_timeout_, &ruvia::redis_config::subscription_ping_interval_}) {
        ruvia::redis_config config{.tls_ = {.mode_ = ruvia::client_tls_mode::disabled}};
        for (const auto invalid : {0ms, -1ms}) {
            config.*field = invalid;
            EXPECT_TRUE(throws_invalid_argument([&] {
                ruvia::redis_client client(worker.loop(), config);
            }));
        }
    }
}

TEST(Ruvia, redis_blocking_commands_ignore_the_ordinary_pool_timeout_and_honor_operation_cancellation) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    ruvia::redis_config config;
    config.command_timeout_ = std::chrono::milliseconds(1);
    ruvia::test::with_connected_redis_client(worker, config, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        auto redis = client.executor();
        const std::array<std::string_view, 1> keys{"queue"};
        const std::array streams{ruvia::redis_stream_read_view{.stream_ = "events", .id_ = ">"}};
        const auto timeout = std::chrono::milliseconds(20);
        auto bounded = redis.with_options({.timeout_ = timeout});

        // The startup peer deliberately sends no command replies. Awaiting each
        // operation must reach its own deadline, not the ordinary pool's 1 ms.
        const auto expect_timeout = [&](auto&& operation) -> ruvia::task<void> {
            bool timed_out = false;
            const auto started = std::chrono::steady_clock::now();
            try {
                (void)co_await std::move(operation);
            } catch (const ruvia::redis_error& error) {
                if (error.code() != ruvia::backend_error_code::timeout) {
                    throw;
                }
                timed_out = true;
            }
            EXPECT_TRUE(timed_out);
            EXPECT_TRUE(std::chrono::steady_clock::now() - started >= timeout);
        };
        co_await expect_timeout(bounded.blpop(keys, ruvia::redis_block_wait::for_duration(std::chrono::seconds(1))));
        co_await expect_timeout(bounded.xread(streams, {.block_ = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(10))}));
        co_await expect_timeout(bounded.xread_group("workers", "consumer", streams, {.block_ = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(10))}));
        const auto huge_wait = ruvia::redis_block_wait::for_duration(std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()});
        co_await expect_timeout(bounded.blpop(keys, huge_wait));
        co_await expect_timeout(bounded.xread(streams, {.block_ = huge_wait}));
        co_await expect_timeout(bounded.xread_group("workers", "consumer", streams, {.block_ = huge_wait}));
        co_await expect_timeout(bounded.command("BLPOP", "queue", "1"));
        co_await expect_timeout(bounded.command<ruvia::redis_key_value>("BLPOP", "queue", "1"));
        co_await expect_timeout(bounded.command("XREAD", "MAXCOUNT", "1", "MAXSIZE", "100", "BLOCK", "0", "STREAMS", "events", "$"));
        co_await expect_timeout(bounded.command("XREADGROUP", "MAXSIZE", "100", "BLOCK", "0", "GROUP", "workers", "consumer", "STREAMS", "events", ">"));

        for (auto args : {std::initializer_list<std::string_view>{"SELECT", "1"}, {"CLIENT", "REPLY", "OFF"}, {"HELLO", "3"}, {"ASKING"}, {"unsubscribe", "a", "b"}, {"PUNSUBSCRIBE", "a"}, {"SUNSUBSCRIBE", "a"}}) {
            bool rejected = false;
            try {
                (void)co_await redis.command(std::span<const std::string_view>(args.begin(), args.size()));
            } catch (const std::invalid_argument&) {
                rejected = true;
            }
            EXPECT_TRUE(rejected);
        }
        for (auto word : {"WAIT", "wait", "WaItAoF"}) {
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)bounded.command(word, "1", "1000");
            }));
            auto transaction = bounded.multi();
            EXPECT_TRUE(throws_invalid_argument([&] {
                transaction.command(word, "1", "1000");
            }));
        }
        for (const auto invalid : {std::numeric_limits<std::int64_t>::min(), std::int64_t{-1}, std::int64_t{0}}) {
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)redis.scan({.count_ = invalid});
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)redis.xread(streams, {.count_ = invalid});
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)redis.xread_group("workers", "consumer", streams, {.count_ = invalid});
            }));
        }
        for (const auto invalid : {static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1, (std::numeric_limits<std::uint64_t>::max)()}) {
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)redis.scan({.count_ = invalid});
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)redis.xread(streams, {.count_ = invalid});
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)redis.xread_group("workers", "consumer", streams, {.count_ = invalid});
            }));
        }

        // Standalone clients always inherit an owner stop token, so indefinite
        // blocking requests are bounded by cancellation rather than rejected.
        ruvia::stop_source cancellation;
        cancellation.request_stop();
        auto cancelled = redis.with_options({.stop_token_ = cancellation.token()});
        const auto expect_cancelled = [&](auto&& operation) -> ruvia::task<void> {
            bool rejected = false;
            try {
                (void)co_await std::move(operation);
            } catch (const ruvia::redis_error& error) {
                if (error.code() != ruvia::backend_error_code::cancelled) {
                    throw;
                }
                rejected = true;
            }
            EXPECT_TRUE(rejected);
        };
        co_await expect_cancelled(cancelled.xread(streams, {.block_ = ruvia::redis_block_wait::indefinitely()}));
        co_await expect_cancelled(cancelled.xread_group("workers", "consumer", streams, {.block_ = ruvia::redis_block_wait::indefinitely()}));
        co_await expect_cancelled(cancelled.blpop(keys, ruvia::redis_block_wait::indefinitely()));
        co_await expect_cancelled(cancelled.blpop(keys, huge_wait));
        co_await expect_cancelled(cancelled.xread(streams, {.block_ = huge_wait}));
        co_await expect_cancelled(cancelled.xread_group("workers", "consumer", streams, {.block_ = huge_wait}));
        co_await expect_cancelled(cancelled.command("BLPOP", "queue", "0"));
    });
}

// Stops `user` only if the request cancellation never arrived, so a request
// token detached by with_options() fails the expectation instead of hanging.
ruvia::task<void> stop_unless_done(const ruvia::worker_ref& worker, ruvia::stop_source& user, ruvia::stop_token done) {
    if (co_await ruvia::sleep_for(worker, std::chrono::seconds(5), std::move(done)) == ruvia::sleep_status::elapsed) {
        user.request_stop();
    }
}

void check_request_cancellation_with_user_token(bool pipeline) {
    using namespace std::chrono_literals;
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io_context);
    ruvia::test::tcp_port_reservation port(io_context);
    ruvia::test::with_connected_redis_client(attachment, {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto loop_for_worker = attachment.loop();
        const auto& worker = loop_for_worker.worker();
        ruvia::stop_source user;
        bool waiting = false;
        std::optional<bool> cancelled_by_request;
        ruvia::router routes(worker);
        routes.install(ruvia::bind_redis("default", client));
        routes.add("GET", "/wait", [&](ruvia::context& context) -> ruvia::task<ruvia::http_response> {
            const std::array<std::string_view, 1> keys{"queue"};
            waiting = true;
            try {
                // The startup peer never replies: only a cancellation ends the wait.
                const auto redis = ruvia::redis(context).with_options({.stop_token_ = user.token()});
                if (pipeline) {
                    auto batch = redis.pipeline();
                    batch.ping();
                    (void)co_await std::move(batch).exec();
                } else {
                    (void)co_await redis.blpop(keys, ruvia::redis_block_wait::indefinitely());
                }
            } catch (const ruvia::redis_error& error) {
                cancelled_by_request = error.code() == ruvia::backend_error_code::cancelled && !user.stop_requested();
            }
            co_return context.text("done");
        });
        routes.freeze();
        ruvia::http_server server(attachment.loop(), {.request_stream_ = [&](ruvia::request_stream& stream) {
            return routes.dispatch(stream);
        }});
        server.append_listener({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
        co_await server.start();

        asio::ip::tcp::socket peer(io_context);
        const auto connected = co_await ruvia::async_asio([&](auto handler) {
            peer.async_connect(port.endpoint(), std::move(handler));
        });
        EXPECT_TRUE(connected.ok());
        constexpr std::string_view request = "GET /wait HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
        const auto written = co_await ruvia::async_asio<std::size_t>([&](auto handler) {
            asio::async_write(peer, asio::buffer(request), std::move(handler));
        });
        EXPECT_TRUE(written.ok());
        for (int attempt = 0; attempt < 2000 && !waiting; ++attempt) {
            (void)co_await ruvia::sleep_for(worker, 1ms);
        }
        EXPECT_TRUE(waiting);

        ruvia::stop_source done;
        ruvia::task_group safety(worker);
        safety.spawn(stop_unless_done(worker, user, done.token()));
        // Server shutdown disconnects the request, which must reach the Redis
        // wait although the handler replaced the user token.
        co_await server.shutdown();
        done.request_stop();
        co_await safety.join();
        ruvia::close_socket(peer);
        EXPECT_EQ(cancelled_by_request, std::optional<bool>(true));
    });
}

TEST(Ruvia, redis_request_session_with_a_user_token_keeps_request_cancellation) {
    check_request_cancellation_with_user_token(false);
}

TEST(Ruvia, redis_pipeline_with_a_user_token_keeps_request_cancellation) {
    check_request_cancellation_with_user_token(true);
}

TEST(Ruvia, redis_stream_read_options_route_claim_as_blocking_and_reject_unknown_options) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    ruvia::test::with_connected_redis_client(worker, {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        auto redis = client.executor();
        auto pipeline = redis.pipeline();
        // CLAIM (Redis 8.4) takes a value; a BLOCK after it still blocks, so the
        // command cannot join a pipeline.
        EXPECT_TRUE(throws_invalid_argument([&] {
            pipeline.command("XREADGROUP", "GROUP", "g", "c", "CLAIM", "1000", "BLOCK", "0", "STREAMS", "s", ">");
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            pipeline.command("xreadgroup", "GROUP", "g", "c", "COUNT", "1", "claim", "5", "NOACK", "block", "10", "STREAMS", "s", ">");
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            pipeline.command("XREADGROUP", "MAXCOUNT", "1", "BLOCK", "0", "GROUP", "g", "c", "STREAMS", "s", ">");
        }));
        pipeline.command("XREADGROUP", "GROUP", "g", "c", "CLAIM", "1000", "NOACK", "STREAMS", "s", ">");
        pipeline.command("XREAD", "COUNT", "1", "STREAMS", "s", "0");
        // An option outside the documented grammar is rejected rather than
        // guessed non-blocking; CLAIM and NOACK belong to XREADGROUP only.
        for (auto args : {std::initializer_list<std::string_view>{"XREADGROUP", "GROUP", "g", "c", "LATER", "STREAMS", "s", ">"}, {"XREADGROUP", "COUNT", "1", "STREAMS", "s", ">"}, {"XREAD", "CLAIM", "1000", "BLOCK", "0", "STREAMS", "s", "0"}, {"XREAD", "NOACK", "STREAMS", "s", "0"}}) {
            const std::span<const std::string_view> command(args.begin(), args.size());
            EXPECT_TRUE(throws_invalid_argument([&] {
                (void)redis.command(command);
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                pipeline.command(command);
            }));
        }
        co_return;
    });
}

TEST(Ruvia, redis_disconnect_during_auth_is_a_connection_failure) {
    using namespace std::chrono_literals;
    scripted_redis_peer peer({std::string{}});
    ruvia::worker_pool pool({.loop_count_ = 1});
    const ruvia::redis_config config{
        .host_ = "127.0.0.1",
        .port_ = peer.port(),
        .password_ = "secret",
        .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
        .pool_size_per_worker_ = 1,
        .connect_timeout_ = 2s,
    };
    ruvia::redis_client client(pool.loop(0), config);
    const auto connect = [&]() -> ruvia::task<void> {
        try {
            co_await client.connect();
            ADD_FAILURE() << "Redis connected without receiving an AUTH reply";
        } catch (const ruvia::redis_error& error) {
            EXPECT_TRUE(error.code() == ruvia::backend_error_code::connect_failed);
        }
        co_await client.shutdown();
    };
    pool.start();
    pool.loop(0).submit(connect()).take_value().take_value();
    pool.request_stop();
    pool.join();
    peer.join();
    ASSERT_EQ(peer.commands().size(), 1U);
    EXPECT_EQ(peer.commands().front().front(), "AUTH");
}

TEST(Ruvia, redis_owned_results_outlive_client_retirement_and_destruction) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    const std::string expected(256, 'v');
    redis_client_test::scripted_redis_peer peer({ruvia::test::redis_bulk_reply(expected)});
    std::optional<ruvia::redis_value> retained;
    {
        ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto redis = connected.executor();
            retained.emplace(co_await redis.command("GET", "key"));
        });
    }
    peer.join();
    ASSERT_TRUE(retained.has_value());
    EXPECT_EQ(retained->string(), std::string_view(expected));
}

ruvia::task<void> verify_tls_connect_defers_credential_io(ruvia::redis_client& client) {
    bool failed = false;
    try {
        co_await client.connect();
    } catch (const ruvia::redis_error& error) {
        failed = error.code() == ruvia::backend_error_code::connect_failed;
    }
    EXPECT_TRUE(failed);
    co_await client.shutdown();
}

TEST(Ruvia, redis_client_tls_constructor_defers_credential_io_until_connect) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(io);
    ruvia::test::tls_identity identity("localhost");
    ruvia::redis_config config{.host_ = "127.0.0.1", .port_ = 6379};
    config.tls_.ca_file_ = identity.ca_file_.parent_path() / "absent-client-ca.pem";
    ruvia::redis_client client(attachment.loop(), config);
    ruvia::test::run_worker_tasks(attachment, verify_tls_connect_defers_credential_io(client));
}

class delayed_connect_redis_peer final {
public:
    delayed_connect_redis_peer() :
        acceptor_(io_, {asio::ip::address_v4::loopback(), 0}),
        thread_([this] {
            asio::co_spawn(io_, serve(), asio::detached);
            io_.run();
        }) {}

    ~delayed_connect_redis_peer() {
        redis_client_test::stop_redis_peer(thread_, acceptor_, socket_);
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

private:
    asio::awaitable<void> serve() {
        using namespace std::chrono_literals;
        asio::steady_timer timer(io_);
        ruvia::test::redis_command_reader reader;
        const auto reply = [&](std::string_view wire, std::chrono::milliseconds delay) -> asio::awaitable<void> {
            (void)co_await reader.read(socket_);
            if (delay > 0ms) {
                timer.expires_after(delay);
                co_await timer.async_wait(asio::use_awaitable);
            }
            co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
        };

        std::error_code ignored;
        try {
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
            co_await reply("+OK\r\n", 0ms);
            co_await reply("$4\r\nhold\r\n", 200ms);
            co_await reply("$6\r\nparked\r\n", 180ms);
            socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
            socket_.close(ignored);

            reader = {};
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
            co_await reply("+OK\r\n", 180ms);
            co_await reply("$11\r\nreconnected\r\n", 180ms);
        } catch (const std::system_error&) {
            // Closing the peer also interrupts a pending accept or read.
        }
        socket_.close(ignored);
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket socket_{io_};
    std::thread thread_;
};

ruvia::task<void> run_redis_hold_pipeline(ruvia::redis_client& client, std::optional<std::string>& out) {
    auto batch = client.executor().pipeline();
    batch.get("hold");
    const auto replies = co_await std::move(batch).exec();
    out = replies.size() == 1 && replies.front().is_string() ? std::optional<std::string>(replies.front().string()) : std::nullopt;
}

ruvia::task<void> run_redis_get_command(ruvia::redis_client& client, std::string_view key, std::optional<std::string>& out) {
    const auto value = co_await client.executor().command("GET", key);
    out = value.is_string() ? std::optional<std::string>(value.string()) : std::nullopt;
}

ruvia::task<void> check_command_timeout_excludes_connect_and_admission(ruvia::redis_client& client, std::optional<std::string>& hold, std::optional<std::string>& parked, std::optional<std::string>& reconnected) {
    using namespace std::chrono_literals;
    co_await client.connect();
    ruvia::task_group tasks(client.worker());
    tasks.spawn(run_redis_hold_pipeline(client, hold));
    tasks.spawn(run_redis_get_command(client, "parked", parked));
    co_await tasks.join();
    (void)co_await ruvia::sleep_for(client.worker(), 15ms);
    co_await run_redis_get_command(client, "reconnected", reconnected);
    co_await client.shutdown();
}

TEST(Ruvia, redis_command_timeout_starts_after_slot_admission_and_connect) {
    using namespace std::chrono_literals;
    delayed_connect_redis_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_config config{
        .host_ = "127.0.0.1",
        .port_ = peer.port(),
        .password_ = "secret",
        .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
        .pool_size_per_worker_ = 1,
        .connect_timeout_ = 5s,
        .command_timeout_ = 300ms,
        .acquire_timeout_ = 5s,
    };
    ruvia::redis_client client(pool.loop(0), config);
    std::optional<std::string> hold;
    std::optional<std::string> parked;
    std::optional<std::string> reconnected;
    pool.start();
    pool.loop(0).submit(check_command_timeout_excludes_connect_and_admission(client, hold, parked, reconnected)).take_value().take_value();
    pool.request_stop();
    pool.join();
    EXPECT_EQ(hold, std::optional<std::string>("hold"));
    EXPECT_EQ(parked, std::optional<std::string>("parked"));
    EXPECT_EQ(reconnected, std::optional<std::string>("reconnected"));
}

}  // namespace redis_client_test

TEST(Ruvia, redis_executor_xread_and_info_encode_decode_and_route_blocking_pool) {
    using namespace std::chrono_literals;
    const auto stream_reply = [](std::string_view first_key) {
        return "*2\r\n*2\r\n" + ruvia::test::redis_bulk_reply(first_key) +
            "*1\r\n*2\r\n$3\r\n1-0\r\n*2\r\n$1\r\nk\r\n$1\r\nv\r\n"
            "*2\r\n$7\r\nstreamB\r\n*1\r\n*2\r\n$3\r\n2-0\r\n*2\r\n$1\r\nx\r\n$1\r\ny\r\n";
    };
    const std::string info_all = "# Server\r\nredis_version:7.0.0\r\n";
    const std::string info_mem = "# Memory\r\nused_memory:1024\r\n";

    // Serve two concurrent connections so the test directly verifies that
    // non-blocking xread/info use the regular pool (connection 0) while
    // blocking xread uses the separate blocking pool (connection 1).
    struct two_pool_redis_peer final {
        struct connection_state final {
            asio::ip::tcp::socket socket_;
            redis_client_test::redis_reply_script script_;
            std::array<char, 1024> buffer_{};

            connection_state(asio::io_context& io, std::vector<std::string> replies) :
                socket_(io),
                script_{std::move(replies)} {}
        };

        two_pool_redis_peer(std::vector<std::string> regular_replies, std::vector<std::string> blocking_replies) :
            acceptor_(io_, {asio::ip::tcp::v4(), 0}),
            conns_{
                connection_state(io_, std::move(regular_replies)),
                connection_state(io_, std::move(blocking_replies)),
            } {
            accept_next(0);
            thread_ = std::thread([this] {
                io_.run();
            });
        }

        ~two_pool_redis_peer() {
            stop();
        }

        [[nodiscard]] std::uint16_t port() const {
            return acceptor_.local_endpoint().port();
        }

        void stop() {
            redis_client_test::stop_redis_peer(thread_, acceptor_, conns_[0].socket_, conns_[1].socket_);
        }

        void accept_next(std::size_t index) {
            if (index >= conns_.size()) {
                return;
            }
            acceptor_.async_accept(conns_[index].socket_, [this, index](const std::error_code& ec) {
                if (!ec) {
                    read_loop(conns_[index]);
                    accept_next(index + 1);
                }
            });
        }

        void read_loop(connection_state& conn) {
            conn.socket_.async_read_some(asio::buffer(conn.buffer_), [this, &conn](const std::error_code& ec, std::size_t bytes) {
                if (ec) {
                    return;
                }
                auto& script = conn.script_;
                script.reader_.append({conn.buffer_.data(), bytes});
                while (auto command = script.reader_.take_command()) {
                    if (!script.send_reply(conn.socket_, std::move(*command))) {
                        return;
                    }
                }
                read_loop(conn);
            });
        }

        asio::io_context io_;
        asio::ip::tcp::acceptor acceptor_;
        std::array<connection_state, 2> conns_;
        std::thread thread_;
    };

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    two_pool_redis_peer peer(
        {
            stream_reply(""),
            stream_reply(""),
            ruvia::test::redis_bulk_reply(info_all),
            ruvia::test::redis_bulk_reply(info_mem),
            ruvia::test::redis_bulk_reply(info_mem),
        },
        {
            "$-1\r\n",
            stream_reply("streamA"),
        });
    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .pool_size_per_worker_ = 1,
                                                  .blocking_pool_size_per_worker_ = 1,
                                              });
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const std::array<ruvia::redis_stream_read_view, 0> empty_streams{};
        const std::array invalid_id{ruvia::redis_stream_read_view{.stream_ = "streamA", .id_ = ""}};
        EXPECT_THROW((void)redis.xread(empty_streams), std::invalid_argument);
        EXPECT_THROW((void)redis.xread(invalid_id), std::invalid_argument);
        EXPECT_THROW((void)redis.xread_group("group", "consumer", empty_streams), std::invalid_argument);
        EXPECT_THROW((void)redis.xread_group("group", "consumer", invalid_id), std::invalid_argument);

        const std::array streams{
            ruvia::redis_stream_read_view{.stream_ = "streamA", .id_ = "0-0"},
            ruvia::redis_stream_read_view{.stream_ = "streamB", .id_ = "1-0"},
        };

        // The empty string is a valid stream key on the regular pool.
        const std::array non_blocking_streams{ruvia::redis_stream_read_view{.stream_ = "", .id_ = "0-0"}, streams[1]};
        const auto non_blocking = co_await redis.xread(non_blocking_streams, {.count_ = ruvia::redis_positive_count(5)});
        EXPECT_TRUE(non_blocking.has_value());
        if (non_blocking.has_value()) {
            EXPECT_EQ(non_blocking->size(), std::size_t{2});
            if (non_blocking->size() == 2) {
                EXPECT_TRUE((*non_blocking)[0].stream().empty());
                EXPECT_EQ((*non_blocking)[0].entries().size(), std::size_t{1});
                if (!(*non_blocking)[0].entries().empty()) {
                    EXPECT_EQ((*non_blocking)[0].entries()[0].id(), "1-0");
                    EXPECT_EQ((*non_blocking)[0].entries()[0].fields().size(), std::size_t{1});
                    if (!(*non_blocking)[0].entries()[0].fields().empty()) {
                        EXPECT_EQ((*non_blocking)[0].entries()[0].fields()[0].key(), "k");
                        EXPECT_EQ((*non_blocking)[0].entries()[0].fields()[0].value(), "v");
                    }
                }
                EXPECT_EQ((*non_blocking)[1].stream(), "streamB");
                if (!(*non_blocking)[1].entries().empty()) {
                    EXPECT_EQ((*non_blocking)[1].entries()[0].id(), "2-0");
                }
            }
        }
        const std::array group_streams{ruvia::redis_stream_read_view{.stream_ = "", .id_ = ">"}, ruvia::redis_stream_read_view{.stream_ = "streamB", .id_ = ">"}};
        const auto grouped = co_await redis.xread_group("group", "consumer", group_streams);
        EXPECT_TRUE(grouped && grouped->size() == 2 && grouped->front().stream().empty() && !grouped->front().entries().empty());
        if (grouped && !grouped->empty() && !grouped->front().entries().empty()) {
            EXPECT_EQ(grouped->front().entries().front().id(), "1-0");
        }

        // Blocking xread routes to the blocking pool (connection 1), encodes BLOCK ms/0, and decodes nil as std::nullopt.
        const auto blocking_nil = co_await redis.with_options({.timeout_ = 2s}).xread(streams, {
                                                                                                   .count_ = ruvia::redis_positive_count(2),
                                                                                                   .block_ = ruvia::redis_block_wait::for_duration(250ms),
                                                                                               });
        EXPECT_FALSE(blocking_nil.has_value());

        const auto blocking_payload = co_await redis.with_options({.timeout_ = 2s}).xread(streams, {
                                                                                                       .block_ = ruvia::redis_block_wait::indefinitely(),
                                                                                                   });
        EXPECT_TRUE(blocking_payload.has_value());
        if (blocking_payload.has_value()) {
            EXPECT_EQ(blocking_payload->size(), std::size_t{2});
        }

        // INFO without and with a section, plus inside a pipeline (regular pool, connection 0).
        EXPECT_EQ(co_await redis.info(), info_all);
        EXPECT_EQ(co_await redis.info("memory"), info_mem);
        auto batch = redis.pipeline();
        batch.info("memory");
        const auto replies = co_await std::move(batch).exec();
        EXPECT_EQ(replies.size(), std::size_t{1});
        if (!replies.empty()) {
            EXPECT_EQ(replies[0].string(), info_mem);
        }
    });
    peer.stop();
    const auto& regular_cmds = peer.conns_[0].script_.commands_;
    ASSERT_EQ(regular_cmds.size(), std::size_t{5});
    EXPECT_EQ(regular_cmds[0], (std::vector<std::string>{"XREAD", "COUNT", "5", "STREAMS", "", "streamB", "0-0", "1-0"}));
    EXPECT_EQ(regular_cmds[1], (std::vector<std::string>{"XREADGROUP", "GROUP", "group", "consumer", "STREAMS", "", "streamB", ">", ">"}));
    EXPECT_EQ(regular_cmds[2], (std::vector<std::string>{"INFO"}));
    EXPECT_EQ(regular_cmds[3], (std::vector<std::string>{"INFO", "memory"}));
    EXPECT_EQ(regular_cmds[4], (std::vector<std::string>{"INFO", "memory"}));

    const auto& blocking_cmds = peer.conns_[1].script_.commands_;
    ASSERT_EQ(blocking_cmds.size(), std::size_t{2});
    EXPECT_EQ(blocking_cmds[0], (std::vector<std::string>{"XREAD", "COUNT", "2", "BLOCK", "250", "STREAMS", "streamA", "streamB", "0-0", "1-0"}));
    EXPECT_EQ(blocking_cmds[1], (std::vector<std::string>{"XREAD", "BLOCK", "0", "STREAMS", "streamA", "streamB", "0-0", "1-0"}));
}

enum class cancelled_reply_kind { raw,
    direct };

static void check_cancelled_redis_wave(cancelled_reply_kind head) {
    using namespace std::chrono_literals;

    struct batch_wave_redis_peer final {
        explicit batch_wave_redis_peer(std::size_t wave_size) :
            wave_size_(wave_size),
            acceptor_(io_, asio::ip::tcp::endpoint(asio::ip::make_address("127.0.0.1"), 0)),
            socket_(io_) {
            accept();
            thread_ = std::thread([this] {
                io_.run();
            });
        }

        ~batch_wave_redis_peer() {
            stop();
        }

        [[nodiscard]] std::uint16_t port() const {
            return acceptor_.local_endpoint().port();
        }

        void release_wave() {
            asio::post(io_, [this] {
                released_ = true;
                maybe_reply();
            });
        }

        void stop() {
            redis_client_test::stop_redis_peer(thread_, acceptor_, socket_);
        }

        void accept() {
            acceptor_.async_accept(socket_, [this](const std::error_code& ec) {
                if (!ec) {
                    ++accepts_;
                    read_loop();
                }
            });
        }

        void maybe_reply() {
            if (received_ < wave_size_ || replied_wave_) {
                return;
            }
            std::error_code ec;
            if (!primed_) {
                // Complete command 0 and leave the decoder for command 1
                // waiting for the rest of its bulk reply before cancellation.
                primed_ = true;
                asio::write(socket_, asio::buffer(std::string_view("$2\r\nv0\r\n$2\r\n")), ec);
            }
            if (!released_) {
                return;
            }
            replied_wave_ = true;
            std::string wire = "v1\r\n";
            for (std::size_t i = 2; i < wave_size_; ++i) {
                const std::string val = "v" + std::to_string(i);
                wire += ruvia::test::redis_bulk_reply(val);
            }
            asio::write(socket_, asio::buffer(wire), ec);
        }

        void read_loop() {
            socket_.async_read_some(asio::buffer(buffer_), [this](const std::error_code& ec, std::size_t bytes) {
                if (ec) {
                    return;
                }
                reader_.append({buffer_.data(), bytes});
                while (reader_.take_command()) {
                    ++received_;
                    if (replied_wave_) {
                        constexpr std::string_view follow = "$5\r\nafter\r\n";
                        std::error_code write_ec;
                        asio::write(socket_, asio::buffer(follow), write_ec);
                    }
                }
                maybe_reply();
                read_loop();
            });
        }

        static ruvia::task<void> run_live_get(ruvia::redis_executor executor, std::string key, std::optional<std::string>& out) {
            out = co_await executor.get(key);
        }

        static ruvia::task<void> run_cancellable_get(ruvia::redis_executor executor, std::string key, cancelled_reply_kind kind, std::optional<std::string>& out, std::optional<std::error_code>& err_out) {
            try {
                if (kind == cancelled_reply_kind::raw) {
                    auto reply = co_await executor.command("GET", key);
                    out = std::move(reply).take_string();
                } else {
                    out = co_await executor.command<std::optional<std::string>>("GET", key);
                }
            } catch (const ruvia::redis_error& err) {
                err_out = err.code();
            }
        }

        std::size_t wave_size_;
        asio::io_context io_;
        asio::ip::tcp::acceptor acceptor_;
        asio::ip::tcp::socket socket_;
        std::array<char, 4096> buffer_{};
        ruvia::test::redis_command_reader reader_;
        std::size_t received_{};
        std::atomic<std::size_t> accepts_{0};
        bool released_{false};
        bool primed_{false};
        bool replied_wave_{false};
        std::thread thread_;
    };

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    batch_wave_redis_peer peer(4);
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
    std::array<std::optional<std::string>, 4> values{};
    std::array<std::optional<std::error_code>, 2> cancelled_codes{};
    std::optional<std::string> after_value;
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        ruvia::stop_source cancel;
        ruvia::task_group first_scope(connected.worker());
        ruvia::task_group live_scope(connected.worker());
        ruvia::task_group cancel_scope(connected.worker());
        for (std::size_t i = 0; i < 4; ++i) {
            std::string key = "k" + std::to_string(i);
            if (i == 0) {
                first_scope.spawn(batch_wave_redis_peer::run_live_get(redis, std::move(key), values[i]));
            } else if (i <= 2) {
                const auto kind = i == 1 ? head : cancelled_reply_kind::direct;
                cancel_scope.spawn(batch_wave_redis_peer::run_cancellable_get(redis.with_options({.stop_token_ = cancel.token()}), std::move(key), kind, values[i], cancelled_codes[i - 1]));
            } else {
                live_scope.spawn(batch_wave_redis_peer::run_live_get(redis, std::move(key), values[i]));
            }
        }
        co_await first_scope.join();
        cancel.request_stop();
        co_await cancel_scope.join();
        peer.release_wave();
        co_await live_scope.join();
        after_value = co_await redis.get("k_after");
    });
    peer.stop();
    EXPECT_EQ(peer.accepts_.load(), std::size_t{1});
    for (const auto code : cancelled_codes) {
        EXPECT_EQ(code, ruvia::backend_error_code::cancelled);
    }
    EXPECT_EQ(values[0], std::optional<std::string>("v0"));
    EXPECT_FALSE(values[1].has_value());
    EXPECT_FALSE(values[2].has_value());
    EXPECT_EQ(values[3], std::optional<std::string>("v3"));
    EXPECT_EQ(after_value, std::optional<std::string>("after"));
}

TEST(Ruvia, redis_pool_shared_pipeline_drains_cancelled_head_and_middle_reply) {
    check_cancelled_redis_wave(cancelled_reply_kind::raw);
    check_cancelled_redis_wave(cancelled_reply_kind::direct);
}

TEST(Ruvia, redis_error_is_nothrow_copyable_and_rejects_unconfigured_context_client) {
    static_assert(std::is_nothrow_copy_constructible_v<ruvia::redis_error>);
    static_assert(std::is_nothrow_move_constructible_v<ruvia::redis_error>);

    const auto response = ruvia::test::with_context(ruvia::test_request::get("/capabilities"), [&](ruvia::context& context_value) -> ruvia::task<void> {
        bool redis_rejected = false;
        try {
            static_cast<void>(ruvia::redis(context_value));
        } catch (const ruvia::redis_error& error) {
            redis_rejected = error.code() == ruvia::backend_error_code::not_configured;
        }
        EXPECT_TRUE(redis_rejected);
        co_return;
    });
    (void)response;
}

TEST(Ruvia, redis_watched_transaction_rejects_further_commands_and_commit_after_swallowed_io_failure) {
    using namespace std::chrono_literals;

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    redis_client_test::scripted_redis_peer peer({
        "+OK\r\n",
        std::string{},  // EOF disconnect on the callback's GET.
    });
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
    bool second_read_rejected = false;
    bool commit_rejected = false;
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        try {
            (void)co_await redis.in_watched_transaction("k", [&](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
                try {
                    (void)co_await tx.get("k");
                    ADD_FAILURE() << "expected I/O failure on disconnected GET";
                } catch (const ruvia::redis_error&) {
                    // Swallow the I/O failure inside the user callback.
                }
                try {
                    (void)co_await tx.get("k2");
                    ADD_FAILURE() << "expected tainted watched session to reject further reads";
                } catch (const ruvia::redis_error& error) {
                    second_read_rejected = (error.code() == ruvia::backend_error_code::io_error);
                }
                tx.queue().set("k", "v");
            });
            ADD_FAILURE() << "expected tainted watched transaction to refuse MULTI/EXEC commit";
        } catch (const ruvia::redis_error& error) {
            commit_rejected = (error.code() == ruvia::backend_error_code::io_error);
        }
    });
    peer.join();
    EXPECT_TRUE(second_read_rejected);
    EXPECT_TRUE(commit_rejected);
    EXPECT_EQ(peer.commands(), (std::vector<std::vector<std::string>>{{"WATCH", "k"}, {"GET", "k"}}));
}

namespace redis_public_contract_test {

template <typename client_type>
concept can_bind_redis_temp_alias = requires(const client_type& c) {
    ruvia::bind_redis(std::string("tmp"), c);
};

template <typename client_type>
concept can_bind_redis_rvalue_client = requires(client_type&& c) {
    ruvia::bind_redis("tmp", std::move(c));
};

template <typename host_type>
concept has_legacy_free_use_redis = requires(host_type& h, const ruvia::redis_config& cfg) {
    ruvia::use_redis(h, cfg);
};

template <typename host_type, typename client_type>
concept has_legacy_free_bind_redis = requires(host_type& h, const client_type& c) {
    ruvia::bind_redis(h, "default", c);
};

template <typename watched_tx_type>
concept can_call_rvalue_watched_tx =
    requires(watched_tx_type&& tx) { std::move(tx).get("k"); } ||
    requires(watched_tx_type&& tx) { std::move(tx).command("PING"); } ||
    requires(watched_tx_type& tx) { std::move(tx.queue()).set("k", "v"); } ||
    requires(watched_tx_type& tx) { std::move(tx.queue()).command("PING"); };

static_assert(!can_bind_redis_temp_alias<ruvia::redis_client>);
static_assert(!can_bind_redis_rvalue_client<ruvia::redis_client>);
static_assert(!has_legacy_free_use_redis<ruvia::test_app>);
static_assert(!has_legacy_free_bind_redis<ruvia::router, ruvia::redis_client>);
static_assert(!can_call_rvalue_watched_tx<ruvia::redis_watch_session>);
static_assert(ruvia::redis_direct_unpackable<std::unordered_map<std::string, std::int64_t>>);
static_assert(!ruvia::redis_direct_unpackable<std::string_view>);
static_assert(!ruvia::redis_direct_unpackable<int&>);
static_assert(!ruvia::redis_direct_unpackable<std::pair<const std::int64_t&, std::string>>);

class contract_redis_install_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/contract-redis-install")
    RUVIA_ROUTES_BEGIN(contract_redis_install_controller)
    RUVIA_GET("/default", check_default);
    RUVIA_GET("/borrowed", ping_borrowed);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> check_default(ruvia::context& c) {
        try {
            (void)ruvia::redis(c);
            co_return c.text("configured");
        } catch (const ruvia::redis_error& err) {
            if (err.code() == ruvia::backend_error_code::not_configured) {
                co_return c.text("not_configured");
            }
            throw;
        }
    }

    ruvia::task<ruvia::http_response> ping_borrowed(ruvia::context& c) {
        const auto echoed = co_await ruvia::redis(c, "borrowed").ping("bound-pong");
        co_return c.text(echoed);
    }
};

}  // namespace redis_public_contract_test

TEST(Ruvia, redis_host_install_and_bind_contracts) {
    using namespace ruvia;
    {
        test_app app;
        const redis_config cfg{.host_ = "127.0.0.1", .port_ = 6379, .tls_ = {.mode_ = client_tls_mode::disabled}};
        app.install(use_redis(cfg))
            .install(clear_redis())
            .controllers<redis_public_contract_test::contract_redis_install_controller>();
        const auto resp = app.dispatch(test_request::get("/contract-redis-install/default"));
        EXPECT_EQ(resp.status(), http_status::ok);
        EXPECT_EQ(resp.body(), "not_configured");
    }

    redis_client_test::scripted_redis_peer peer({"$10\r\nbound-pong\r\n"});
    worker_pool pool({.loop_count_ = 1});
    auto loop = pool.loop(0);
    redis_client client(loop, ruvia::test::redis_peer_config(peer.port()));
    pool.start();
    loop.submit(client.connect()).take_value().take_value();
    {
        test_app app(loop);
        app.install(bind_redis("borrowed", client))
            .controllers<redis_public_contract_test::contract_redis_install_controller>();
        const auto resp = app.dispatch(test_request::get("/contract-redis-install/borrowed"));
        EXPECT_EQ(resp.status(), http_status::ok);
        EXPECT_EQ(resp.body(), "bound-pong");
    }
    loop.submit(client.shutdown()).take_value().take_value();
    pool.join();
    peer.join();
}

TEST(Ruvia, redis_watched_transaction_commit_conflict_rollback_escape_and_lane_contracts) {
    using namespace std::chrono_literals;

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    redis_client_test::scripted_redis_peer peer({
        // 1. void callback optimistic commit: WATCH k -> GET k -> MULTI -> SET k 11 -> EXEC
        "+OK\r\n",
        "$2\r\n10\r\n",
        "+OK\r\n",
        "+QUEUED\r\n",
        "*1\r\n+OK\r\n",
        // 2. value callback optimistic commit: WATCH k -> GET k -> MULTI -> INCR k -> EXEC
        "+OK\r\n",
        "$2\r\n11\r\n",
        "+OK\r\n",
        "+QUEUED\r\n",
        "*1\r\n:12\r\n",
        // 3. void callback WATCH conflict (EXEC returns nil):
        "+OK\r\n",
        "+OK\r\n",
        "+QUEUED\r\n",
        "*-1\r\n",
        // 4. value callback WATCH conflict (EXEC returns nil):
        "+OK\r\n",
        "+OK\r\n",
        "+QUEUED\r\n",
        "*-1\r\n",
        // 5. callback throws after WATCH + GET + queue().set -> UNWATCH, then pool reuse GET:
        "+OK\r\n",
        "$2\r\n12\r\n",
        "+OK\r\n",
        "$5\r\nreuse\r\n",
        // 6. escaped cold tasks (WATCH + UNWATCH on empty queue):
        "+OK\r\n",
        "+OK\r\n",
        // 7. concurrent lane conflict inside callback (WATCH + first GET + UNWATCH):
        "+OK\r\n",
        "$2\r\nok\r\n",
        "+OK\r\n",
    });

    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));

    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});

        // 1. void callback commit -> true
        const bool void_committed = co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
            const auto cur = co_await tx.get("k");
            EXPECT_EQ(cur, std::optional<std::string>("10"));
            tx.queue().set("k", "11");
        });
        EXPECT_TRUE(void_committed);

        // 2. value callback commit -> optional<int64_t>(12)
        const auto val_committed = co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<std::int64_t> {
            const auto cur = co_await tx.command<std::optional<std::string>>("GET", "k");
            EXPECT_EQ(cur, std::optional<std::string>("11"));
            tx.queue().incr("k");
            co_return std::int64_t{12};
        });
        EXPECT_EQ(val_committed, std::optional<std::int64_t>(12));

        // 3 & 4. WATCH conflict -> false / std::nullopt
        const bool void_conflict = co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
            tx.queue().set("k", "x");
            co_return;
        });
        EXPECT_FALSE(void_conflict);

        const auto val_conflict = co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<int> {
            tx.queue().set("k", "x");
            co_return 99;
        });
        EXPECT_FALSE(val_conflict.has_value());

        // 5. Exception in callback sends UNWATCH and returns clean connection to pool
        EXPECT_THROW(
            (void)co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
            (void)co_await tx.get("k");
            tx.queue().set("k", "aborted");
            throw std::runtime_error("user abort");
        }),
            std::runtime_error);
        EXPECT_EQ(co_await redis.get("k"), std::optional<std::string>("reuse"));

        // 6. Escaped cold tasks across all 3 paths throw std::logic_error outside callback
        std::optional<ruvia::task<std::optional<std::string>>> escaped_typed;
        std::optional<ruvia::task<ruvia::redis_value>> escaped_raw;
        std::optional<ruvia::task<std::optional<std::string>>> escaped_unpacked;
        (void)co_await redis.in_watched_transaction("k", [&](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
            escaped_typed.emplace(tx.get("k"));
            escaped_raw.emplace(tx.command("GET", "k"));
            escaped_unpacked.emplace(tx.command<std::optional<std::string>>("GET", "k"));
            co_return;
        });
        EXPECT_THROW((void)co_await std::move(*escaped_typed), std::logic_error);
        EXPECT_THROW((void)co_await std::move(*escaped_raw), std::logic_error);
        EXPECT_THROW((void)co_await std::move(*escaped_unpacked), std::logic_error);

        // 7. Concurrent lane conflict inside callback throws std::logic_error
        bool lane_conflict_detected = false;
        (void)co_await redis.in_watched_transaction("k", [&](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
            peer.hold_next_reply();
            ruvia::task_group scope(connected.worker());
            const auto first_read = [&tx]() -> ruvia::task<void> {
                EXPECT_EQ(co_await tx.get("k"), std::optional<std::string>("ok"));
            };
            const auto second_read = [&tx, &lane_conflict_detected]() -> ruvia::task<void> {
                try {
                    (void)co_await tx.get("k2");
                } catch (const std::logic_error&) {
                    lane_conflict_detected = true;
                }
            };
            scope.spawn(first_read());
            scope.spawn(second_read());
            peer.release_held_reply();
            co_await scope.join();
        });
        EXPECT_TRUE(lane_conflict_detected);
    });
    peer.join();
}
