#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <future>
#include <initializer_list>
#include <istream>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/streambuf.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "backend_client_fixture.h"
#include "http_server_fixture.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/context.h"
#include "ruvia/event_loop.h"
#include "ruvia/http_server.h"
#include "ruvia/redis_executor.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_scope.h"
#include "ruvia/test_app.h"
#include "worker_task_fixture.h"

namespace redis_client_test {

template <typename surface_type>
concept const_redis_commands = requires(const surface_type& redis, std::span<const std::string_view> keys, std::span<const ruvia::redis_stream_read_view> streams) {
    redis.ping();
    redis.info();
    redis.info("memory");
    redis.set("key", "value");
    redis.mget("a", "b");
    redis.mget(keys);
    redis.hset("hash", "a", "1", "b", "2");
    redis.hmget("hash", "a", "b");
    redis.command("GET", "key");
    redis.blpop(keys, ruvia::redis_block_wait::indefinitely());
    redis.brpop("key", ruvia::redis_block_wait::indefinitely());
    redis.xread(streams);
    redis.xread_group("group", "consumer", streams);
};

static_assert(const_redis_commands<ruvia::redis_executor>);
static_assert(!const_redis_commands<ruvia::redis_pipeline>);
static_assert(!const_redis_commands<ruvia::redis_transaction>);

template <typename batch_type>
concept redis_batch_value_categories = requires(batch_type& batch, batch_type&& temporary) {
    { batch.set("key", "value").mget("key").command("PING") } -> std::same_as<batch_type&>;
    { std::move(temporary).set("key", "value").mget("key").command("PING") } -> std::same_as<batch_type&&>;
    { std::move(temporary).set("key", "value").exec() } -> std::same_as<ruvia::task<std::vector<ruvia::redis_value>>>;
};

static_assert(redis_batch_value_categories<ruvia::redis_pipeline>);
static_assert(redis_batch_value_categories<ruvia::redis_transaction>);

template <typename batch_type>
concept const_redis_batch_append = requires(const batch_type& batch) {
    batch.set("key", "value");
};
static_assert(!const_redis_batch_append<ruvia::redis_pipeline>);
static_assert(!const_redis_batch_append<ruvia::redis_transaction>);

template <typename fn_type>
bool throws_invalid_argument(fn_type&& fn) {
    try {
        fn();
        return false;
    } catch (const std::invalid_argument&) {
        return true;
    }
}

TEST(Ruvia, redis_block_wait_saturates_before_narrowing_and_rounds_up) {
    using namespace std::chrono_literals;
    const auto huge = std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()};
    const auto saturated = ruvia::redis_block_wait::for_duration(huge);
    EXPECT_TRUE(!saturated.infinite());
    EXPECT_TRUE(saturated.duration() == std::chrono::milliseconds::max());
    EXPECT_TRUE(ruvia::redis_block_wait::for_duration(std::chrono::duration<std::uint64_t>{(std::numeric_limits<std::uint64_t>::max)()}).duration() == std::chrono::milliseconds::max());
    EXPECT_TRUE(ruvia::redis_block_wait::for_duration(1ns).duration() == 1ms);
    EXPECT_TRUE(ruvia::redis_block_wait::for_duration(1001us).duration() == 2ms);
    EXPECT_TRUE(ruvia::redis_block_wait::for_duration(2s).duration() == 2000ms);
    EXPECT_TRUE(throws_invalid_argument([] {
        (void)ruvia::redis_block_wait::for_duration(0ms);
    }));
    EXPECT_TRUE(throws_invalid_argument([] {
        (void)ruvia::redis_block_wait::for_duration(-1ns);
    }));
    EXPECT_TRUE(throws_invalid_argument([] {
        (void)ruvia::redis_block_wait::for_duration(-1ms);
    }));
    const auto infinite = ruvia::redis_block_wait::indefinitely();
    EXPECT_TRUE(infinite.infinite());
    EXPECT_TRUE(!infinite.duration().has_value());
}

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

template <typename exercise_type>
void with_live_redis_commands(exercise_type exercise) {
    const auto* port_text = std::getenv("RUVIA_REDIS_COMMANDS_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to an isolated Redis instance";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_config config;
    config.port_ = port;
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
    } else if constexpr (std::invocable<exercise_type&, ruvia::redis_client&, ruvia::event_loop, const ruvia::redis_config&>) {
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) {
            return exercise(connected, worker.loop(), config);
        });
    } else {
        ruvia::test::drive_backend_client(worker, client, exercise);
    }
}

TEST(Ruvia, redis_watched_empty_transaction_retires_connection_when_unwatch_is_denied) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& admin, event_loop loop, const redis_config& config) -> task<void> {
        const auto control = admin.executor();
        const auto username = test::isolated_name("ruvia_watch_denied");
        auto restricted_config = config;
        restricted_config.username_ = username;
        EXPECT_EQ(co_await control.command<std::string>("ACL", "SETUSER", username, "reset", "on", "nopass", "~" + username, "+watch", "+ping"), "OK");
        std::exception_ptr failure;
        try {
            redis_client restricted(loop, restricted_config);
            auto exercise = [&](redis_client& connected) -> task<void> {
                const auto redis = connected.executor();
                try {
                    (void)co_await redis.in_watched_transaction(username, [](redis_watched_transaction& tx) -> task<void> {
                        EXPECT_EQ(co_await tx.ping("watched"), "watched");
                    });
                    ADD_FAILURE() << "expected UNWATCH to be denied";
                } catch (const redis_error& error) {
                    EXPECT_EQ(error.code(), backend_error_code::command_failed);
                    EXPECT_NE(std::string_view(error.what()).find("NOPERM"), std::string_view::npos);
                }

                // Disabling a user prevents new authentication without disconnecting existing clients.
                EXPECT_EQ(co_await control.command<std::string>("ACL", "SETUSER", username, "off"), "OK");
                try {
                    co_await redis.ping();
                    ADD_FAILURE() << "the pool reused the watched connection";
                } catch (const redis_error& error) {
                    EXPECT_EQ(error.code(), backend_error_code::connect_failed);
                }
                EXPECT_EQ(co_await control.command<std::string>("ACL", "SETUSER", username, "on"), "OK");
                EXPECT_EQ(co_await redis.ping("fresh"), "fresh");
            };
            co_await test::exercise_backend_client(restricted, exercise);
        } catch (...) {
            failure = std::current_exception();
        }
        EXPECT_EQ(co_await control.command<std::int64_t>("ACL", "DELUSER", username), 1);
        if (failure != nullptr) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, redis_shared_batches_preserve_binary_commands_across_large_and_small_writes) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        constexpr std::string_view small("small\0payload", 13);
        std::string large(96 * 1024, 'x');
        large[4096] = '\0';
        const auto expect_echo = [](ruvia::redis_executor executor, std::string_view payload) -> ruvia::task<void> {
            const auto reply = co_await executor.command("ECHO", payload);
            EXPECT_EQ(reply.string(), payload);
        };
        for (const bool large_first : {false, true}) {
            const std::string_view large_view(large);
            ruvia::task_scope wave(connected.worker());
            wave.spawn(expect_echo(redis, large_first ? large_view : small));
            wave.spawn(expect_echo(redis, large_first ? small : large_view));
            co_await wave.join();
            co_await expect_echo(redis, small);
        }
    });
}

TEST(Ruvia, redis_single_command_pipeline_preserves_binary_payloads_on_a_reused_connection) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:pipeline:single");
        constexpr std::string_view small("small\0payload", 13);
        std::string large(96 * 1024, 'x');
        large[4096] = '\0';
        for (const auto payload : {std::string_view(large), small, std::string_view(large)}) {
            auto batch = redis.pipeline();
            batch.command("SET", key, payload, "EX", "60");
            const auto replies = co_await std::move(batch).exec();
            [&replies] {
                ASSERT_EQ(replies.size(), 1U);
                EXPECT_EQ(replies.front().string(), "OK");
            }();
            const auto stored = co_await redis.get(key);
            EXPECT_EQ(stored, std::optional<std::string_view>(payload));
        }
        EXPECT_EQ(co_await redis.del(key), 1);
    });
}

TEST(Ruvia, redis_nullable_commands_distinguish_wrong_type_from_missing_replies) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:nullable:wrong-type");
        EXPECT_EQ(co_await redis.hset(key, "field", "preserved"), 1);

        const auto expect_wrong_type = [](auto operation) -> ruvia::task<void> {
            try {
                (void)co_await std::move(operation);
                ADD_FAILURE() << "expected a Redis wrong-type error, not a nullable result";
            } catch (const ruvia::redis_error& error) {
                EXPECT_EQ(error.code(), ruvia::backend_error_code::command_failed);
                EXPECT_NE(std::string_view(error.what()).find("WRONGTYPE"), std::string_view::npos);
            }
        };
        const std::array keys{std::string_view(key)};
        const std::array streams{ruvia::redis_stream_read_view{.stream_ = key, .id_ = "0-0"}};
        co_await expect_wrong_type(redis.get(key));
        co_await expect_wrong_type(redis.set(key, "replacement", {.previous_value_ = ruvia::redis_set_previous_value_policy::return_}));
        co_await expect_wrong_type(redis.zscore(key, "member"));
        co_await expect_wrong_type(redis.blpop(keys, ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(50))));
        co_await expect_wrong_type(redis.xread(streams));

        EXPECT_EQ(co_await redis.hget(key, "field"), "preserved");
        EXPECT_EQ(co_await redis.del(key), 1);
    });
}

std::chrono::milliseconds redis_time_milliseconds(const ruvia::redis_value& reply) {
    const auto parts = reply.array();
    if (parts.size() != 2) {
        throw std::runtime_error("Redis TIME did not return seconds and microseconds");
    }
    const auto seconds = std::chrono::seconds(parts[0].as<std::int64_t>().value());
    const auto microseconds = std::chrono::microseconds(parts[1].as<std::int64_t>().value());
    return std::chrono::floor<std::chrono::milliseconds>(seconds + microseconds);
}

TEST(Ruvia, redis_absolute_expiration_and_persist_against_live_redis) {
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:absolute-expiration:\0key"sv);
        constexpr auto binary = "a\0b"sv;
        const auto now = std::chrono::floor<std::chrono::seconds>(redis_time_milliseconds(co_await redis.command("TIME")));
        const auto future = now + 1h;
        const auto past = now - 1h;
        (void)co_await redis.del(key);

        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), -2);
        EXPECT_FALSE(co_await redis.persist(key));
        EXPECT_TRUE((co_await redis.set(key, binary)).applied());
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), -1);

        EXPECT_EQ((co_await redis.command("EXPIREAT", key, std::to_string(future.count()))).integer(), 1);
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), (future + 0ms).count());
        EXPECT_EQ(co_await redis.get(key), std::optional<std::string>(binary));

        // A sub-millisecond absolute input rounds up without losing the millisecond offset.
        EXPECT_TRUE(co_await redis.expire_at(key, std::chrono::system_clock::time_point{future + 123ms + 1us}));
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), (future + 124ms).count());
        EXPECT_EQ((co_await redis.pttl(key)).state(), ruvia::redis_ttl_state::expiring);

        const auto set = co_await redis.command("SET", key, ""sv, "PXAT", std::to_string((future + 321ms).count()));
        EXPECT_EQ(set.string(), "OK");
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), (future + 321ms).count());
        const std::optional<std::string> empty("");
        EXPECT_EQ(co_await redis.get(key), empty);

        EXPECT_TRUE(co_await redis.persist(key));
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), -1);
        const auto persistent = co_await redis.pttl(key);
        EXPECT_EQ(persistent.state(), ruvia::redis_ttl_state::persistent);
        EXPECT_FALSE(persistent.remaining().has_value());
        EXPECT_EQ(co_await redis.get(key), empty);
        EXPECT_FALSE(co_await redis.persist(key));

        const auto past_time = std::chrono::system_clock::time_point{past};
        EXPECT_TRUE(co_await redis.expire_at(key, past_time));
        EXPECT_FALSE((co_await redis.get(key)).has_value());
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), -2);
        const auto missing = co_await redis.pttl(key);
        EXPECT_EQ(missing.state(), ruvia::redis_ttl_state::missing);
        EXPECT_FALSE(missing.remaining().has_value());
        EXPECT_FALSE(co_await redis.expire_at(key, past_time));

        EXPECT_TRUE((co_await redis.set(key, binary)).applied());
        const auto set_past = co_await redis.command("SET", key, ""sv, "PXAT", std::to_string((past + 321ms).count()));
        EXPECT_EQ(set_past.string(), "OK");
        EXPECT_FALSE((co_await redis.get(key)).has_value());
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), -2);
        (void)co_await redis.del(key);
    });
}

TEST(Ruvia, redis_rename_preserves_source_expiration_against_live_redis) {
    using namespace std::chrono_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto source = ruvia::test::isolated_name("ruvia:rename-expiration:source");
        const auto destination = ruvia::test::isolated_name("ruvia:rename-expiration:destination");
        const auto deadline = redis_time_milliseconds(co_await redis.command("TIME")) + 1h;
        const std::optional<std::string> source_value("source value");
        const std::optional<std::string> destination_value("destination value");

        EXPECT_TRUE((co_await redis.set(source, *source_value)).applied());
        EXPECT_TRUE((co_await redis.set(destination, *destination_value)).applied());
        EXPECT_TRUE(co_await redis.expire_at(source, std::chrono::system_clock::time_point{deadline}));
        const auto source_expiry = (co_await redis.command("PEXPIRETIME", source)).integer();
        EXPECT_EQ(source_expiry, deadline.count());

        EXPECT_FALSE(co_await redis.rename_nx(source, destination));
        EXPECT_EQ(co_await redis.get(destination), destination_value);
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", source)).integer(), source_expiry);
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", destination)).integer(), -1);

        co_await redis.rename(source, destination);
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", destination)).integer(), source_expiry);
        EXPECT_EQ(co_await redis.get(destination), source_value);
        EXPECT_FALSE(co_await redis.exists(source));
        EXPECT_EQ(co_await redis.del(destination), 1);
    });
}

TEST(Ruvia, redis_set_expiration_replacement_against_live_redis) {
    using namespace std::chrono_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:set-expiration:replacement");
        const auto now = redis_time_milliseconds(co_await redis.command("TIME"));
        const auto first_deadline = now + 24h + 123ms;
        const auto second_deadline = first_deadline + 48h + 456ms;
        const auto past_deadline = now - 24h;

        (void)co_await redis.command("SET", key, "initial", "PXAT", std::to_string(first_deadline.count()));
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), first_deadline.count());

        EXPECT_TRUE((co_await redis.set(key, "retained", {.expiration_ = ruvia::redis_set_expiration::keep_existing()})).applied());
        EXPECT_EQ(co_await redis.get(key), std::optional<std::string>("retained"));
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), first_deadline.count());

        (void)co_await redis.command("SET", key, "replaced", "PXAT", std::to_string(second_deadline.count()));
        EXPECT_EQ(co_await redis.get(key), std::optional<std::string>("replaced"));
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), second_deadline.count());

        EXPECT_TRUE((co_await redis.set(key, "persistent")).applied());
        EXPECT_EQ(co_await redis.get(key), std::optional<std::string>("persistent"));
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), -1);

        (void)co_await redis.command("SET", key, "expired", "PXAT", std::to_string(past_deadline.count()));
        EXPECT_EQ(co_await redis.get(key), std::nullopt);
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), -2);
    });
}

TEST(Ruvia, redis_relative_expiration_units_against_live_redis) {
    using namespace std::chrono_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:relative-expiration:units");
        (void)co_await redis.del(key);
        EXPECT_FALSE(co_await redis.expire(key, 3601s));
        EXPECT_FALSE(co_await redis.pexpire(key, 7200123ms));
        EXPECT_EQ((co_await redis.ttl(key)).state(), ruvia::redis_ttl_state::missing);
        EXPECT_TRUE((co_await redis.set(key, "value")).applied());
        EXPECT_EQ((co_await redis.ttl(key)).state(), ruvia::redis_ttl_state::persistent);

        const auto check_expiration = [&](ruvia::redis_transaction batch, std::chrono::milliseconds duration) -> ruvia::task<void> {
            batch.command("PEXPIRETIME", key).ttl(key).pttl(key).command("TIME");
            const auto [before, applied, deadline, seconds, milliseconds, after] =
                co_await std::move(batch).exec_as<ruvia::redis_value, bool, ruvia::redis_value, ruvia::redis_ttl, ruvia::redis_ttl, ruvia::redis_value>();
            const auto start = redis_time_milliseconds(before);
            const auto end = redis_time_milliseconds(after);
            const auto expires = std::chrono::milliseconds(deadline.integer());
            EXPECT_TRUE(applied);
            EXPECT_LE(start + duration, expires);
            EXPECT_LE(expires, end + duration);
            EXPECT_EQ(seconds.state(), ruvia::redis_ttl_state::expiring);
            EXPECT_EQ(milliseconds.state(), ruvia::redis_ttl_state::expiring);
            EXPECT_LE(expires - end, milliseconds.remaining().value());
            EXPECT_LE(milliseconds.remaining().value(), expires - start);
            // Redis reports TTL rounded to the nearest second, while PTTL
            // retains the millisecond offset.
            EXPECT_EQ(seconds.remaining(), std::chrono::floor<std::chrono::seconds>(milliseconds.remaining().value() + 500ms));
        };
        co_await check_expiration(redis.multi().command("TIME").expire(key, 3601s), 3601s);
        co_await check_expiration(redis.multi().command("TIME").pexpire(key, 7200123ms), 7200123ms);
        EXPECT_EQ(co_await redis.get(key), std::optional<std::string>("value"));
        (void)co_await redis.del(key);
    });
}

template <typename entry_type, typename scan_type>
ruvia::task<void> check_live_redis_scan(const ruvia::redis_executor& redis, std::string_view command, std::string_view key, std::string_view match, const std::set<entry_type>& expected, bool sparse, scan_type scan) {
    SCOPED_TRACE(command);
    constexpr std::string_view no_match = "ruvia:cursor-scan:absent:*";
    for (const auto pattern : {match, no_match}) {
        if (!sparse && pattern == no_match) {
            continue;
        }
        SCOPED_TRACE(pattern == no_match ? "no matches" : "binary matches");
        std::set<entry_type> raw_entries;
        std::set<entry_type> typed_entries;
        bool raw_continued_empty = false;
        bool typed_continued_empty = false;
        std::string cursor("0");
        ruvia::redis_scan_options options{.match_ = pattern};
        for (int batch = 0; batch < 1024 && (batch == 0 || cursor != "0" || options.cursor_); ++batch) {
            // COUNT can change between calls and is a hint, not a batch size.
            const int count = 1 + batch % 2;
            if (batch == 0 || cursor != "0") {
                const auto count_text = std::to_string(count);
                std::array<std::string_view, 7> args{command, key, cursor, "MATCH", pattern, "COUNT", count_text};
                std::span<const std::string_view> command_args(args);
                if (key.empty()) {
                    args[1] = command;
                    command_args = command_args.subspan(1);
                }
                const auto reply = co_await redis.command(command_args);
                const auto envelope = reply.array();
                if (envelope.size() != 2) {
                    ADD_FAILURE() << "Expected a cursor and an entries array";
                    co_return;
                }
                const auto cursor_text = envelope[0].string();
                std::uint64_t native_cursor = 0;
                const auto [end, error] = std::from_chars(cursor_text.data(), cursor_text.data() + cursor_text.size(), native_cursor);
                if (error != std::errc{} || end != cursor_text.data() + cursor_text.size() || (native_cursor == 0 && cursor_text != "0")) {
                    ADD_FAILURE() << "Expected native decimal cursor text, got " << cursor_text;
                    co_return;
                }
                cursor.assign(cursor_text);
                const auto entries = envelope[1].array();
                raw_continued_empty |= native_cursor != 0 && entries.empty();
                if constexpr (std::same_as<entry_type, std::string>) {
                    for (const auto& entry : entries) {
                        raw_entries.emplace(entry.string());
                    }
                } else {
                    if (entries.size() % 2 != 0) {
                        ADD_FAILURE() << "Expected a flat array of pairs";
                        co_return;
                    }
                    for (std::size_t index = 0; index < entries.size(); index += 2) {
                        if constexpr (std::same_as<entry_type, std::pair<std::string, double>>) {
                            EXPECT_TRUE(entries[index + 1].is_string());
                            raw_entries.emplace(entries[index].string(), entries[index + 1].template as<double>().value());
                        } else {
                            raw_entries.emplace(entries[index].string(), entries[index + 1].string());
                        }
                    }
                }
            }
            if (batch == 0 || options.cursor_) {
                options.count_ = count;
                const auto page = co_await scan(options);
                options.cursor_ = page.next_cursor();
                EXPECT_EQ(page.done(), !options.cursor_);
                typed_continued_empty |= !page.done() && page.entries().empty();
                for (const auto& entry : page.entries()) {
                    if constexpr (std::same_as<entry_type, std::string>) {
                        typed_entries.emplace(entry);
                    } else if constexpr (std::same_as<entry_type, std::pair<std::string, double>>) {
                        typed_entries.emplace(entry.value(), entry.score());
                    } else {
                        typed_entries.emplace(entry.key(), entry.value());
                    }
                }
            }
        }
        EXPECT_EQ(cursor, "0");
        EXPECT_FALSE(options.cursor_);
        if (pattern == no_match) {
            EXPECT_TRUE(raw_continued_empty);
            EXPECT_TRUE(typed_continued_empty);
            EXPECT_TRUE(raw_entries.empty());
            EXPECT_TRUE(typed_entries.empty());
        } else {
            // Redis permits duplicates and does not promise scan order.
            EXPECT_EQ(raw_entries, expected);
            EXPECT_EQ(typed_entries, expected);
        }
    }
}

TEST(Ruvia, redis_scan_family_continues_empty_filtered_batches_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto hash = ruvia::test::isolated_name("ruvia:cursor-scan:hash"sv);
        const auto set = ruvia::test::isolated_name("ruvia:cursor-scan:set"sv);
        const auto sorted = ruvia::test::isolated_name("ruvia:cursor-scan:sorted"sv);
        // The shared suffix keeps the pattern from matching other processes' keys.
        const auto match = ruvia::test::isolated_name("ruvia:cursor-scan:match:\0*"sv);
        const auto first = ruvia::test::isolated_name("ruvia:cursor-scan:match:\0a"sv);
        const auto second = ruvia::test::isolated_name("ruvia:cursor-scan:match:\0b"sv);
        const auto decoy = ruvia::test::isolated_name("ruvia:cursor-scan:match:text"sv);
        constexpr auto first_value = "value\0tail"sv;
        constexpr auto second_value = ""sv;

        auto setup = redis.pipeline();
        auto cleanup = redis.pipeline();
        setup.del(hash, set, sorted).set(first, "").set(second, "").set(decoy, "");
        setup.hset(hash, first, first_value, second, second_value, decoy, "ignored");
        setup.sadd(set, first).sadd(set, second).sadd(set, decoy);
        setup.zadd(sorted, -1.25, first).zadd(sorted, 2.5, second).zadd(sorted, 1, decoy);
        cleanup.del(hash, set, sorted, first, second, decoy);
        (void)co_await std::move(setup).exec();

        const std::set<std::string> names{std::string(first), std::string(second)};
        const std::set<std::pair<std::string, std::string>> fields{{std::string(first), std::string(first_value)}, {std::string(second), std::string(second_value)}};
        const std::set<std::pair<std::string, double>> scores{{std::string(first), -1.25}, {std::string(second), 2.5}};
        for (const bool sparse : {false, true}) {
            SCOPED_TRACE(sparse ? "sparse collection" : "small collection");
            if (sparse) {
                // Long entries put the collections beyond the default compact encodings.
                auto pad = redis.pipeline();
                const auto filler = ruvia::test::isolated_name("ruvia:cursor-scan:filler"sv) + ":" + std::string(64, 'x');
                for (int index = 0; index < 64; ++index) {
                    const auto name = filler + std::to_string(index);
                    pad.set(name, "").hset(hash, name, "").sadd(set, name).zadd(sorted, 0, name);
                    cleanup.del(name);
                }
                (void)co_await std::move(pad).exec();
                co_await check_live_redis_scan(redis, "SCAN", {}, match, names, sparse, [&](auto options) {
                    return redis.scan(options);
                });
            }
            // Redis can return all matching entries from a small collection despite COUNT 1.
            co_await check_live_redis_scan(redis, "HSCAN", hash, match, fields, sparse, [&](auto options) {
                return redis.hscan(hash, options);
            });
            co_await check_live_redis_scan(redis, "SSCAN", set, match, names, sparse, [&](auto options) {
                return redis.sscan(set, options);
            });
            co_await check_live_redis_scan(redis, "ZSCAN", sorted, match, scores, sparse, [&](auto options) {
                return redis.zscan(sorted, options);
            });
        }
        (void)co_await std::move(cleanup).exec();
    });
}

TEST(Ruvia, redis_list_commands_against_live_redis) {
    using namespace std::chrono_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto other = ruvia::test::isolated_name("ruvia:list:other");
        const auto queue = ruvia::test::isolated_name("ruvia:list:queue");
        const auto traffic = ruvia::test::isolated_name("ruvia:list:traffic");
        const auto missing = ruvia::test::isolated_name("ruvia:list:missing");
        constexpr std::string_view binary("a\0b", 3);
        const std::optional<std::string> empty("");
        const auto wait = ruvia::redis_block_wait::for_duration(25ms);
        const auto indefinite = ruvia::redis_block_wait::indefinitely();
        (void)co_await redis.del("", other, queue, traffic, missing);

        EXPECT_EQ(co_await redis.rpush("", binary), 1);
        EXPECT_EQ(co_await redis.lpush("", std::string_view{}), 2);
        EXPECT_EQ(co_await redis.lrange("", 0, -1), (std::vector<std::string>{"", std::string(binary)}));
        EXPECT_EQ(co_await redis.lpop(""), empty);
        EXPECT_EQ(co_await redis.rpop(""), std::optional<std::string>(binary));
        EXPECT_FALSE((co_await redis.lpop("")).has_value());
        EXPECT_EQ(co_await redis.lpush("", "tail"), 1);
        EXPECT_EQ(co_await redis.rpush("", ""), 2);
        EXPECT_EQ(co_await redis.rpop(""), empty);
        EXPECT_EQ(co_await redis.lpop(""), std::optional<std::string>("tail"));
        EXPECT_FALSE((co_await redis.rpop("")).has_value());

        // Redis scans the supplied keys left to right even for BRPOP; only
        // the end of the chosen list changes.
        EXPECT_EQ(co_await redis.rpush(other, "other-left"), 1);
        EXPECT_EQ(co_await redis.rpush(other, ""), 2);
        EXPECT_EQ(co_await redis.rpush("", ""), 1);
        EXPECT_EQ(co_await redis.rpush("", binary), 2);
        const std::array<std::string_view, 3> left_keys{missing, "", other};
        const std::array<std::string_view, 3> right_keys{missing, other, ""};
        const auto left = co_await redis.blpop(left_keys, wait);
        EXPECT_TRUE(left && left->key().empty() && left->value().empty());
        const auto right = co_await redis.brpop(right_keys, wait);
        EXPECT_TRUE(right && right->key() == other && right->value().empty());
        const auto left_remaining = co_await redis.blpop(left_keys, wait);
        EXPECT_TRUE(left_remaining && left_remaining->key().empty() && left_remaining->value() == binary);
        const auto right_remaining = co_await redis.brpop(left_keys, wait);
        EXPECT_TRUE(right_remaining && right_remaining->key() == other && right_remaining->value() == "other-left");
        EXPECT_FALSE((co_await redis.blpop(left_keys, wait)).has_value());
        EXPECT_FALSE((co_await redis.brpop(right_keys, wait)).has_value());

        // The public finite wait accepts the saturated millisecond duration;
        // Redis must still accept the command and pop an immediately ready item.
        const auto saturated_wait = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds::max());
        const auto bounded = redis.with_options({.timeout_ = 3s});
        EXPECT_EQ(co_await redis.rpush(queue, binary), 1);
        const auto saturated_left = co_await bounded.blpop(queue, saturated_wait);
        EXPECT_TRUE(saturated_left && saturated_left->key() == queue && saturated_left->value() == binary);
        EXPECT_EQ(co_await redis.lpush(queue, ""), 1);
        const auto saturated_right = co_await bounded.brpop(queue, saturated_wait);
        EXPECT_TRUE(saturated_right && saturated_right->key() == queue && saturated_right->value().empty());

        const auto wait_for_blocked_clients = [&](std::string_view field) -> ruvia::task<bool> {
            const auto deadline = std::chrono::steady_clock::now() + 1s;
            do {
                if ((co_await redis.info("clients")).find(field) != std::string::npos) {
                    co_return true;
                }
                (void)co_await ruvia::sleep_for(connected.worker(), 5ms);
            } while (std::chrono::steady_clock::now() < deadline);
            co_return false;
        };
        constexpr std::string_view blocked = "\r\nblocked_clients:1\r\n";
        constexpr std::string_view unblocked = "\r\nblocked_clients:0\r\n";

        ruvia::stop_source cancellation;
        ruvia::task_scope cancelling(connected.worker());
        const auto cancelled_pop = [&]() -> ruvia::task<void> {
            std::optional<std::error_code> code;
            try {
                (void)co_await redis.with_options({.timeout_ = 3s, .stop_token_ = cancellation.token()}).blpop(queue, indefinite);
            } catch (const ruvia::redis_error& failure) {
                code = failure.code();
            }
            EXPECT_EQ(code, ruvia::backend_error_code::cancelled);
        };
        const auto run_while_blocked = [&]() -> ruvia::task<void> {
            EXPECT_TRUE(co_await wait_for_blocked_clients(blocked));
            for (int i = 0; i < 16; ++i) {
                const auto value = std::to_string(i);
                EXPECT_EQ(co_await redis.rpush(traffic, value), 1);
                EXPECT_EQ(co_await redis.lpop(traffic), std::optional<std::string>(value));
            }
            cancellation.request_stop();
        };
        cancelling.spawn(cancelled_pop());
        cancelling.spawn(run_while_blocked());
        co_await cancelling.join();
        EXPECT_TRUE(co_await wait_for_blocked_clients(unblocked));

        ruvia::task_scope waking(connected.worker());
        const auto wake_pop = [&]() -> ruvia::task<void> {
            const auto value = co_await redis.with_options({.timeout_ = 3s}).brpop(queue, indefinite);
            EXPECT_TRUE(value && value->key() == queue && value->value() == binary);
        };
        const auto push_after_block = [&]() -> ruvia::task<void> {
            EXPECT_TRUE(co_await wait_for_blocked_clients(blocked));
            EXPECT_EQ(co_await redis.lpush(queue, binary), 1);
        };
        waking.spawn(wake_pop());
        waking.spawn(push_after_block());
        co_await waking.join();
        EXPECT_FALSE((co_await redis.rpop(queue)).has_value());
    });
}

TEST(Ruvia, redis_list_indices_and_binary_membership_against_live_redis) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name(std::string_view("ruvia:list:indices\0source", 25));
        constexpr std::string_view binary("item\0a", 6);
        constexpr std::string_view neighbor("item\0b", 6);
        constexpr auto minimum = (std::numeric_limits<std::int64_t>::min)();
        constexpr auto maximum = (std::numeric_limits<std::int64_t>::max)();
        (void)co_await redis.del(key);

        const std::vector<std::string> initial{"head", std::string(binary), "", std::string(neighbor), std::string(binary), "tail"};
        (void)co_await redis.command("RPUSH", key, "head", binary, "", neighbor, binary, "tail");
        EXPECT_EQ(co_await redis.lrange(key, minimum, maximum), initial);
        EXPECT_EQ(co_await redis.lrange(key, -5, -3), (std::vector<std::string>{std::string(binary), "", std::string(neighbor)}));
        EXPECT_TRUE((co_await redis.lrange(key, -2, -3)).empty());
        EXPECT_EQ(co_await redis.lindex(key, -4), std::optional<std::string>(""));
        EXPECT_EQ(co_await redis.lindex(key, -7), std::nullopt);
        EXPECT_EQ(co_await redis.lindex(key, minimum), std::nullopt);
        EXPECT_EQ(co_await redis.lindex(key, maximum), std::nullopt);

        co_await redis.lset(key, -1, binary);
        EXPECT_EQ(co_await redis.lrem(key, -1, binary), 1);
        const auto last = co_await redis.command("LPOS", key, binary, "RANK", "-1");
        EXPECT_EQ(last.integer(), 4);
        EXPECT_EQ(co_await redis.lrem(key, 1, binary), 1);
        EXPECT_EQ(co_await redis.lrange(key, -3, -1), (std::vector<std::string>{"", std::string(neighbor), std::string(binary)}));
        co_await redis.ltrim(key, -3, -1);
        (void)co_await redis.rpush(key, binary);
        EXPECT_EQ(co_await redis.lrem(key, 0, binary), 2);
        EXPECT_EQ(co_await redis.lrange(key, 0, -1), (std::vector<std::string>{"", std::string(neighbor)}));
        EXPECT_TRUE((co_await redis.command("LPOS", key, binary)).is_null());
        const auto absent_matches = co_await redis.command("LPOS", key, binary, "COUNT", "0");
        EXPECT_TRUE(absent_matches.array().empty());

        co_await redis.ltrim(key, maximum, -1);
        const auto absent_range = co_await redis.command("LRANGE", key, "-2", "-1");
        EXPECT_TRUE(absent_range.array().empty());
        EXPECT_TRUE((co_await redis.command("LINDEX", key, "-1")).is_null());
        EXPECT_EQ(co_await redis.lrem(key, 0, binary), 0);
    });
}

TEST(Ruvia, redis_set_algebra_and_store_to_source_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto left = ruvia::test::isolated_name("ruvia:set:algebra:\0left"sv);
        const auto right = ruvia::test::isolated_name("ruvia:set:algebra:right"sv);
        const auto drained = ruvia::test::isolated_name("ruvia:set:algebra:drained"sv);
        const auto absent = ruvia::test::isolated_name("ruvia:set:algebra:absent"sv);
        constexpr auto binary = "a\0"sv;
        constexpr auto high_byte = "a\x80"sv;
        (void)co_await redis.del(left, right, drained, absent);
        EXPECT_EQ((co_await redis.command("SADD", left, "", binary, "a")).integer(), 3);
        EXPECT_EQ((co_await redis.command("SADD", right, "", binary, high_byte)).integer(), 3);

        EXPECT_EQ(co_await redis.sadd(drained, ""), 1);
        const auto empty_member = co_await redis.command("SRANDMEMBER", drained);
        EXPECT_EQ(empty_member.as<std::string_view>(), std::optional(""sv));
        EXPECT_EQ(co_await redis.srand_member(drained), std::optional<std::string>(""));
        EXPECT_EQ(co_await redis.spop(drained), std::optional<std::string>(""));
        EXPECT_FALSE(co_await redis.exists(drained));
        EXPECT_FALSE((co_await redis.spop(drained)).has_value());
        EXPECT_TRUE((co_await redis.command("SRANDMEMBER", absent)).is_null());

        const auto expect_members = [](const std::vector<std::string>& members, const std::set<std::string_view>& expected) {
            EXPECT_EQ(members.size(), expected.size());
            EXPECT_EQ((std::set<std::string_view>{members.begin(), members.end()}), expected);
        };
        const auto expect_raw_members = [](const ruvia::redis_value& reply, const std::set<std::string_view>& expected) {
            ASSERT_TRUE(reply.is_array());
            const auto members = reply.array();
            EXPECT_EQ(members.size(), expected.size());
            std::set<std::string_view> observed;
            for (const auto& member : members) {
                ASSERT_TRUE(member.is_string());
                observed.insert(member.string());
            }
            EXPECT_EQ(observed, expected);
        };

        expect_members(co_await redis.sinter(left, right, left), {"", binary});
        expect_raw_members(co_await redis.command("SINTER", left, right, left), {"", binary});
        EXPECT_TRUE((co_await redis.sinter(left, absent)).empty());
        expect_raw_members(co_await redis.command("SINTER", left, drained), {});

        const std::array<std::string_view, 4> union_keys{absent, left, right, left};
        expect_members(co_await redis.sunion(union_keys), {"", binary, "a", high_byte});
        expect_raw_members(co_await redis.command("SUNION", absent, left, right, left), {"", binary, "a", high_byte});
        EXPECT_TRUE((co_await redis.sunion(absent, drained)).empty());
        expect_raw_members(co_await redis.command("SUNION", absent, drained), {});

        expect_members(co_await redis.sdiff(left, right, right), {"a"});
        expect_members(co_await redis.sdiff(right, left), {high_byte});
        expect_members(co_await redis.sdiff(left, absent, drained), {"", binary, "a"});
        expect_raw_members(co_await redis.command("SDIFF", right, left, left), {high_byte});
        EXPECT_TRUE((co_await redis.sdiff(left, right, left)).empty());
        EXPECT_TRUE((co_await redis.sdiff(absent, left)).empty());
        expect_raw_members(co_await redis.command("SDIFF", drained, left), {});

        // STORE computes the result before replacing a destination that is also an input.
        EXPECT_EQ((co_await redis.command("SINTERSTORE", right, left, right)).integer(), 2);
        expect_members(co_await redis.smembers(right), {"", binary});
        EXPECT_EQ(co_await redis.sadd(right, high_byte), 1);
        EXPECT_EQ((co_await redis.command("SUNIONSTORE", left, left, right)).integer(), 4);
        expect_members(co_await redis.smembers(left), {"", binary, "a", high_byte});
        EXPECT_EQ((co_await redis.command("SDIFFSTORE", right, left, right)).integer(), 1);
        expect_members(co_await redis.smembers(right), {"a"});
        EXPECT_EQ((co_await redis.command("SDIFFSTORE", left, left, right)).integer(), 3);
        expect_members(co_await redis.smembers(left), {"", binary, high_byte});
        EXPECT_EQ((co_await redis.command("SDIFFSTORE", left, left, left)).integer(), 0);
        EXPECT_FALSE(co_await redis.exists(left));
        expect_raw_members(co_await redis.command("SMEMBERS", left), {});

        (void)co_await redis.del(left, right, drained, absent);
    });
}

TEST(Ruvia, redis_typed_set_membership_distinguishes_absent_and_removed_members_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:set:typed-membership"sv);
        constexpr auto member = "active\0pending"sv;
        constexpr auto other = "active"sv;
        (void)co_await redis.del(key);

        EXPECT_FALSE(co_await redis.sis_member(key, member));
        EXPECT_EQ(co_await redis.sadd(key, member), 1);

        auto transaction = redis.multi();
        transaction.sis_member(key, member).sis_member(key, other).srem(key, member).sis_member(key, member);
        const auto [present, absent, removed, after_removal] =
            co_await std::move(transaction).exec_as<bool, bool, std::int64_t, bool>();
        EXPECT_TRUE(present);
        EXPECT_FALSE(absent);
        EXPECT_EQ(removed, 1);
        EXPECT_FALSE(after_removal);
        EXPECT_FALSE(co_await redis.sis_member(key, member));
        (void)co_await redis.del(key);
    });
}

TEST(Ruvia, redis_sorted_set_score_boundaries_and_tie_order_against_live_redis) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:zset:boundaries");
        constexpr auto infinity = std::numeric_limits<double>::infinity();
        constexpr auto max_finite = (std::numeric_limits<double>::max)();
        constexpr auto min_subnormal = std::numeric_limits<double>::denorm_min();
        constexpr auto integer_edge = 0x1p53;
        constexpr std::string_view binary("a\0", 2);
        constexpr std::string_view high_byte("\x80", 1);
        constexpr std::array<std::pair<std::string_view, double>, 12> expected{{
            {"first", -infinity},
            {"smallest", -max_finite},
            {"negative subnormal", -min_subnormal},
            {"", 0},
            {"a", 0},
            {binary, 0},
            {high_byte, 0},
            {"positive subnormal", min_subnormal},
            {"integer edge", integer_edge},
            {"next double", integer_edge + 2},
            {"largest", max_finite},
            {"last", infinity},
        }};

        (void)co_await redis.del(key);
        // Reverse insertion distinguishes bytewise ordering from insertion order.
        for (auto item = expected.rbegin(); item != expected.rend(); ++item) {
            EXPECT_EQ(co_await redis.zadd(key, item->second, item->first), 1);
            EXPECT_EQ(co_await redis.zscore(key, item->first), std::optional<double>(item->second));
        }

        const auto ranked = co_await redis.zrange_with_scores(key, 0, -1);
        EXPECT_EQ(ranked.size(), expected.size());
        for (std::size_t index = 0; index < ranked.size() && index < expected.size(); ++index) {
            EXPECT_EQ(ranked[index].value(), expected[index].first);
            EXPECT_EQ(ranked[index].score(), expected[index].second);
        }
        EXPECT_EQ(co_await redis.zrange(key, 3, -6), (std::vector<std::string>{"", "a", std::string(binary), std::string(high_byte)}));
        EXPECT_EQ(co_await redis.zcount(key, -infinity, infinity), static_cast<std::int64_t>(expected.size()));
        EXPECT_EQ(co_await redis.zcount(key, -max_finite, max_finite), 10);
        EXPECT_EQ(co_await redis.zcount(key, -infinity, -infinity), 1);
        EXPECT_EQ(co_await redis.zcount(key, infinity, infinity), 1);
        EXPECT_EQ(co_await redis.zcount(key, -min_subnormal, min_subnormal), 6);
        EXPECT_EQ(co_await redis.zcount(key, 0, 0), 4);
        EXPECT_EQ(co_await redis.zcount(key, min_subnormal, min_subnormal), 1);
        EXPECT_EQ(co_await redis.zcount(key, integer_edge, integer_edge + 2), 2);
        EXPECT_EQ(co_await redis.zcount(key, integer_edge + 2, integer_edge), 0);
        (void)co_await redis.del(key);
    });
}

TEST(Ruvia, redis_stream_commands_accept_saturated_finite_wait_against_live_redis) {
    using namespace std::chrono_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto stream = ruvia::test::isolated_name("ruvia:stream:saturated-block");
        constexpr std::string_view entry_id = "1-0";
        constexpr std::string_view group = "readers";
        const auto redis = connected.executor().with_options({.timeout_ = 3s});
        (void)co_await redis.del(stream);
        const auto appended = co_await redis.command("XADD", stream, entry_id, "body", "ready");
        EXPECT_EQ(appended.string(), entry_id);
        const auto created = co_await redis.command("XGROUP", "CREATE", stream, group, "0-0");
        EXPECT_EQ(created.string(), "OK");

        const auto expect_ready = [stream, entry_id](const std::optional<std::vector<ruvia::redis_stream_read_result>>& result) {
            ASSERT_TRUE(result.has_value());
            ASSERT_EQ(result->size(), std::size_t{1});
            const auto& messages = result->front();
            EXPECT_EQ(messages.stream(), stream);
            ASSERT_EQ(messages.entries().size(), std::size_t{1});
            EXPECT_EQ(messages.entries().front().id(), entry_id);
            const auto fields = messages.entries().front().fields();
            ASSERT_EQ(fields.size(), std::size_t{1});
            EXPECT_EQ(fields.front().key(), "body");
            EXPECT_EQ(fields.front().value(), "ready");
        };
        const auto wait = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds::max());
        const std::array from_start{ruvia::redis_stream_read_view{.stream_ = stream, .id_ = "0-0"}};
        const std::array undelivered{ruvia::redis_stream_read_view{.stream_ = stream, .id_ = ">"}};
        expect_ready(co_await redis.xread(from_start, {.block_ = wait}));
        expect_ready(co_await redis.xread_group(group, "consumer", undelivered, {.block_ = wait}));
        EXPECT_EQ(co_await redis.del(stream), 1);
    });
}

TEST(Ruvia, redis_stream_group_history_and_acknowledgement_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto stream = ruvia::test::isolated_name("ruvia:stream:group-history"sv);
        constexpr auto group = "readers"sv;
        constexpr auto consumer = "alice"sv;
        constexpr auto field = "field\0\r\n\xff"sv;
        constexpr auto value = "value\0\r\n\xff"sv;
        const auto redis = connected.executor();
        (void)co_await redis.del(stream);
        (void)co_await redis.command("XADD", stream, "1-0", "", "", field, value);
        (void)co_await redis.command("XADD", stream, "2-0", "body", "to be deleted");
        (void)co_await redis.command("XADD", stream, "3-0", "body", "without acknowledgement");
        (void)co_await redis.command("XGROUP", "CREATE", stream, group, "0-0");

        const auto expect_entries = [stream](const std::optional<std::vector<ruvia::redis_stream_read_result>>& result, std::initializer_list<std::string_view> ids) {
            ASSERT_TRUE(result);
            ASSERT_EQ(result->size(), 1U);
            EXPECT_EQ(result->front().stream(), stream);
            const auto entries = result->front().entries();
            ASSERT_EQ(entries.size(), ids.size());
            std::size_t index = 0;
            for (const auto id : ids) {
                EXPECT_EQ(entries[index].id(), id);
                ++index;
            }
        };
        const auto expect_first_entry = [&](const std::optional<std::vector<ruvia::redis_stream_read_result>>& result) {
            ASSERT_NO_FATAL_FAILURE(expect_entries(result, {"1-0"}));
            const auto fields = result->front().entries().front().fields();
            ASSERT_EQ(fields.size(), 2U);
            EXPECT_TRUE(fields[0].key().empty());
            EXPECT_TRUE(fields[0].value().empty());
            EXPECT_EQ(fields[1].key(), field);
            EXPECT_EQ(fields[1].value(), value);
        };
        const std::array undelivered{ruvia::redis_stream_read_view{.stream_ = stream, .id_ = ">"}};
        const std::array from_start{ruvia::redis_stream_read_view{.stream_ = stream, .id_ = "0-0"}};
        const std::array after_first{ruvia::redis_stream_read_view{.stream_ = stream, .id_ = "1-0"}};
        const ruvia::redis_xread_group_options no_ack{.acknowledgement_ = ruvia::redis_xread_group_acknowledgement_policy::no_ack};

        expect_first_entry(co_await redis.xread_group(group, consumer, undelivered, {.count_ = 1}));
        expect_entries(co_await redis.xread_group(group, "bob", from_start), {});
        expect_entries(co_await redis.xread_group(group, consumer, after_first), {});
        expect_first_entry(co_await redis.xread_group(group, consumer, from_start));
        expect_entries(co_await redis.xread_group(group, consumer, undelivered, {.count_ = 1}), {"2-0"});

        const auto deleted = co_await redis.command("XDEL", stream, "2-0");
        EXPECT_EQ(deleted.integer(), 1);
        const auto expect_deleted_payload = [stream](const ruvia::redis_value& raw) {
            ASSERT_EQ(raw.array().size(), 1U);
            const auto source = raw.array().front().array();
            ASSERT_EQ(source.size(), 2U);
            EXPECT_EQ(source[0].string(), stream);
            ASSERT_EQ(source[1].array().size(), 1U);
            const auto entry = source[1].array().front().array();
            ASSERT_EQ(entry.size(), 2U);
            EXPECT_EQ(entry[0].string(), "2-0");
            EXPECT_TRUE(entry[1].is_null());
        };
        expect_deleted_payload(co_await redis.command("XREADGROUP", "GROUP", group, consumer, "STREAMS", stream, "1-0"));
        const auto expect_deleted_entry = [&](const std::optional<std::vector<ruvia::redis_stream_read_result>>& result) {
            ASSERT_NO_FATAL_FAILURE(expect_entries(result, {"2-0"}));
            EXPECT_TRUE(result->front().entries().front().fields().empty());
        };
        expect_deleted_entry(co_await redis.xread_group(group, consumer, after_first, no_ack));
        expect_entries(co_await redis.xread_group(group, consumer, undelivered, no_ack), {"3-0"});
        EXPECT_FALSE((co_await redis.xread_group(group, consumer, undelivered)).has_value());

        // NOACK skips new entries but does not remove an existing pending record.
        const auto acknowledged = co_await redis.command("XACK", stream, group, "1-0", "2-0", "3-0", "4-0");
        EXPECT_EQ(acknowledged.integer(), 2);
        const auto repeated_ack = co_await redis.command("XACK", stream, group, "1-0", "2-0");
        EXPECT_EQ(repeated_ack.integer(), 0);
        expect_entries(co_await redis.xread_group(group, consumer, from_start), {});
        EXPECT_EQ(co_await redis.del(stream), 1);
    });
}

TEST(Ruvia, redis_eval_preserves_error_values_alongside_typed_batch_replies) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        constexpr std::string_view script = "return redis.error_reply('ERR invalid script input')";
        constexpr std::string_view missing_digest = "0000000000000000000000000000000000000000";
        const auto expect_error = [](const ruvia::redis_value& reply, std::string_view prefix) {
            ASSERT_TRUE(reply.is_error());
            EXPECT_TRUE(reply.error().starts_with(prefix)) << reply.error();
        };

        const auto redis = connected.executor();
        expect_error(co_await redis.eval(script), "ERR invalid script input");
        expect_error(co_await redis.eval_sha(missing_digest), "NOSCRIPT ");

        auto pipeline = redis.pipeline();
        pipeline.eval(script).ping("pipeline");
        const auto [script_error, pipeline_echo] = co_await std::move(pipeline).exec_as<ruvia::redis_value, std::string>();
        expect_error(script_error, "ERR invalid script input");
        EXPECT_EQ(pipeline_echo, "pipeline");

        auto transaction = redis.multi();
        transaction.eval_sha(missing_digest).ping("transaction");
        const auto [cache_miss, transaction_echo] = co_await std::move(transaction).exec_as<ruvia::redis_value, std::string>();
        expect_error(cache_miss, "NOSCRIPT ");
        EXPECT_EQ(transaction_echo, "transaction");
    });
}

TEST(Ruvia, redis_direct_pairs_distinguish_flat_nested_and_nullable_replies) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        using pairs = std::vector<std::pair<std::string, std::optional<bool>>>;
        const pairs expected{{"missing", std::nullopt}, {"off", false}, {"on", true}};
        const auto flat = co_await redis.command<pairs>("EVAL", "return {'missing',false,'off',0,'on',1}", "0");
        const auto nested = co_await redis.command<pairs>("EVAL", "return {{'missing',false},{'off',0},{'on',1}}", "0");
        EXPECT_EQ(flat, expected);
        EXPECT_EQ(nested, expected);
        EXPECT_FALSE(co_await redis.command<std::optional<pairs>>("EVAL", "return false", "0"));

        for (const auto script : {"return {'x',1,'y'}", "return {{'x',1},'y',0}", "return {'x',1,{'y',0},0}"}) {
            try {
                (void)co_await redis.command<pairs>("EVAL", script, "0");
                ADD_FAILURE() << "accepted malformed pair layout: " << script;
            } catch (const ruvia::redis_error& error) {
                EXPECT_EQ(error.code(), ruvia::backend_error_code::protocol_error);
            }
        }
        try {
            (void)co_await redis.command<pairs>("EVAL", "return {{'bad',2},{'later',1}}", "0");
            ADD_FAILURE() << "accepted a non-boolean integer";
        } catch (const ruvia::conversion_error& error) {
            EXPECT_EQ(error.code(), ruvia::conversion_error::code_type::invalid_format);
        }
        const auto scored = co_await redis.command<ruvia::redis_scored_value>("EVAL", "return {'member','-inf'}", "0");
        EXPECT_EQ(scored.value(), "member");
        EXPECT_EQ(scored.score(), -std::numeric_limits<double>::infinity());
    });
}

TEST(Ruvia, redis_transaction_converts_mixed_nested_replies_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto stream = ruvia::test::isolated_name("ruvia:transaction:nested:events"sv);
        const auto missing = ruvia::test::isolated_name("ruvia:transaction:nested:missing"sv);
        constexpr auto binary_field = "note\0raw"sv;
        const auto redis = connected.executor();
        (void)co_await redis.del(stream, missing);

        auto transaction = redis.multi();
        transaction.command("XADD", stream, "1-0", binary_field, "", "ratio", "-1.25");
        transaction.command("XREAD", "STREAMS", stream, "0-0").command("XREAD", "STREAMS", stream, "1-0");
        transaction.get(missing).hget_all(missing).get(stream);
        transaction.exists(missing).exists(stream).command("EXISTS", stream, stream).command("TTL", missing);
        const auto replies = co_await std::move(transaction).exec();
        EXPECT_EQ(co_await redis.del(stream), 1);

        [&] {
            using ruvia::conversion_error;
            const auto expect_conversion_error = []<typename value_type>(const ruvia::redis_value& value, conversion_error::code_type expected) {
                try {
                    (void)value.as<value_type>();
                    ADD_FAILURE() << "Unexpected conversion success";
                } catch (const conversion_error& failure) {
                    EXPECT_EQ(failure.code(), expected);
                }
            };

            ASSERT_EQ(replies.size(), 10U);
            EXPECT_EQ(replies[0].as<std::string_view>(), std::optional("1-0"sv));
            const auto streams = replies[1].array();
            ASSERT_EQ(streams.size(), 1U);
            const auto read = streams[0].array();
            ASSERT_EQ(read.size(), 2U);
            EXPECT_EQ(read[0].as<std::string_view>(), std::optional<std::string_view>(stream));
            const auto entries = read[1].array();
            ASSERT_EQ(entries.size(), 1U);
            const auto entry = entries[0].array();
            ASSERT_EQ(entry.size(), 2U);
            EXPECT_EQ(entry[0].as<std::string_view>(), std::optional("1-0"sv));
            const auto fields = entry[1].array();
            ASSERT_EQ(fields.size(), 4U);
            EXPECT_EQ(fields[0].as<std::string_view>(), std::optional(binary_field));
            EXPECT_EQ(fields[1].as<std::string_view>(), std::optional(""sv));
            EXPECT_EQ(fields[2].as<std::string_view>(), std::optional("ratio"sv));
            EXPECT_EQ(fields[3].as<double>(), std::optional(-1.25));

            EXPECT_TRUE(replies[2].is_null());  // XREAD with no newer entries
            EXPECT_EQ(replies[2].as<double>(), std::nullopt);
            EXPECT_EQ(replies[3].as<std::string_view>(), std::nullopt);  // GET on a missing key
            ASSERT_TRUE(replies[4].is_array());
            EXPECT_TRUE(replies[4].array().empty());
            expect_conversion_error.template operator()<std::string_view>(replies[4], conversion_error::code_type::invalid_format);
            ASSERT_TRUE(replies[5].is_error());
            EXPECT_TRUE(replies[5].error().starts_with("WRONGTYPE "));
            EXPECT_EQ(replies[6].as<bool>(), std::optional(false));
            EXPECT_EQ(replies[7].as<bool>(), std::optional(true));

            expect_conversion_error.template operator()<bool>(replies[8], conversion_error::code_type::invalid_format);
            EXPECT_EQ(replies[9].as<std::int16_t>(), std::optional<std::int16_t>(-2));
            expect_conversion_error.template operator()<std::uint16_t>(replies[9], conversion_error::code_type::out_of_range);
        }();
    });
}

TEST(Ruvia, redis_mget_owns_span_keys_and_preserves_non_string_positions) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto key = ruvia::test::isolated_name("ruvia:mget:span:\0binary"sv);
        const auto hash = ruvia::test::isolated_name("ruvia:mget:span:hash"sv);
        const auto missing = ruvia::test::isolated_name("ruvia:mget:span:missing"sv);
        const auto empty = ruvia::test::isolated_name("ruvia:mget:span:empty"sv);
        constexpr auto payload = "a\0b"sv;
        const auto redis = connected.executor();
        (void)co_await redis.del(key, hash, missing, empty);
        EXPECT_TRUE((co_await redis.set(key, payload)).applied());
        EXPECT_TRUE((co_await redis.set(empty, "")).applied());
        EXPECT_EQ(co_await redis.hset(hash, "field", "value"), 1);

        const auto lookup = [&] {
            std::string name(key);
            const std::array<std::string_view, 7> keys{hash, name, missing, empty, name, hash, missing};
            auto pending = redis.mget(std::span<const std::string_view>(keys));
            name.back() = 'x';
            return pending;
        };
        const auto values = co_await lookup();
        const auto native = co_await redis.command("MGET", hash, key, missing, empty, key, hash, missing);
        EXPECT_EQ(co_await redis.del(key, hash, empty), 3);

        const std::vector<std::optional<std::string>> expected{
            std::nullopt, std::string(payload), std::nullopt, "", std::string(payload), std::nullopt, std::nullopt
        };
        EXPECT_EQ(values, expected);
        [&] {
            const auto entries = native.array();
            ASSERT_EQ(entries.size(), expected.size());
            for (std::size_t i = 0; i < entries.size(); ++i) {
                SCOPED_TRACE(i);
                if (expected[i]) {
                    EXPECT_EQ(entries[i].string(), *expected[i]);
                } else {
                    EXPECT_TRUE(entries[i].is_null());
                }
            }
        }();
    });
}

TEST(Ruvia, redis_hash_commands_preserve_binary_fields_and_distinguish_nil_from_empty) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        using hash_field = std::pair<std::string_view, std::string_view>;
        const auto key = ruvia::test::isolated_name("ruvia:hash:typed"sv);
        constexpr auto field = "field\0with a binary suffix\r\n\xff"sv;
        constexpr auto payload = "value\0with a binary suffix\r\n\xff"sv;
        const auto redis = connected.executor();
        (void)co_await redis.del(key);
        EXPECT_THROW((void)redis.hset(key, std::span<const hash_field>{}), std::invalid_argument);
        EXPECT_THROW((void)redis.hmget(key, std::span<const std::string_view>{}), std::invalid_argument);
        EXPECT_EQ(co_await redis.hget(key, field), std::nullopt);
        EXPECT_TRUE((co_await redis.hget_all(key)).empty());
        const auto native_missing = co_await redis.command("HGETALL", key);
        EXPECT_EQ(co_await redis.hmget(key, field, ""), (std::vector<std::optional<std::string>>{std::nullopt, std::nullopt}));

        const auto insert = [&] {
            std::string name(field);
            std::string value(payload);
            const std::array<hash_field, 2> fields{{{name, value}, {{}, {}}}};
            auto pending = redis.hset(key, fields);
            name.front() = 'x';
            value.front() = 'x';
            return pending;
        };
        EXPECT_EQ(co_await insert(), 2);
        EXPECT_EQ(co_await redis.hset(key, "", ""), 0);
        EXPECT_EQ(co_await redis.hset(key, "", "", "updated", "first", "updated", "last"), 1);
        EXPECT_EQ(co_await redis.hget(key, ""), std::optional<std::string>(""));
        EXPECT_EQ(co_await redis.hget(key, "missing"), std::nullopt);

        const auto single = co_await redis.hget(key, field);
        const auto lookup = [&] {
            std::string name(field);
            const std::array<std::string_view, 5> fields{name, "missing", {}, "updated", name};
            auto pending = redis.hmget(key, fields);
            name.front() = 'x';
            return pending;
        };
        const auto values = co_await lookup();
        const auto all = co_await redis.hget_all(key);
        const auto native = co_await redis.command("HGETALL", key);
        EXPECT_EQ(co_await redis.del(key), 1);

        EXPECT_EQ(single, std::optional<std::string>(payload));
        EXPECT_EQ(values, (std::vector<std::optional<std::string>>{std::string(payload), std::nullopt, "", "last", std::string(payload)}));
        std::set<std::pair<std::string_view, std::string_view>> pairs;
        for (const auto& entry : all) {
            pairs.emplace(entry.key(), entry.value());
        }
        EXPECT_EQ(all.size(), 3);
        const std::set<std::pair<std::string_view, std::string_view>> expected{{"", ""}, {field, payload}, {"updated", "last"}};
        EXPECT_EQ(pairs, expected);

        // RESP2 HGETALL returns an empty array for a missing key and a
        // flat array of alternating bulk strings for a populated hash.
        [&] {
            ASSERT_TRUE(native_missing.is_array());
            EXPECT_TRUE(native_missing.array().empty());
            ASSERT_TRUE(native.is_array());
            const auto entries = native.array();
            ASSERT_EQ(entries.size(), 2 * expected.size());
            std::set<std::pair<std::string_view, std::string_view>> native_pairs;
            for (std::size_t i = 0; i < entries.size(); i += 2) {
                ASSERT_TRUE(entries[i].is_string());
                ASSERT_TRUE(entries[i + 1].is_string());
                native_pairs.emplace(entries[i].string(), entries[i + 1].string());
            }
            EXPECT_EQ(native_pairs, expected);
        }();
    });
}

TEST(Ruvia, redis_hash_pipeline_distinguishes_empty_fields_and_values_against_live_redis) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        using hash_values = std::vector<std::optional<std::string>>;
        const auto key = ruvia::test::isolated_name("ruvia:hash:pipeline:target");
        const auto neighbor = ruvia::test::isolated_name("ruvia:hash:pipeline:neighbor");
        const auto redis = connected.executor();
        (void)co_await redis.del(key, neighbor);
        EXPECT_EQ(co_await redis.hset(neighbor, "", "neighbor", "blank", "", "keeper", "untouched"), 3);

        auto pipeline = redis.pipeline();
        pipeline.hset(key, "", "unnamed", "blank", "first", "keeper", "untouched", "blank", "");
        pipeline.hmget(key, "blank", "missing", "", "blank", "missing");
        pipeline.hexists(key, "").hexists(key, "blank").hexists(key, "missing").hlen(key);
        const auto [added, values, has_empty_field, has_empty_value, has_missing_field, count] = co_await std::move(pipeline).exec_as<std::int64_t, hash_values, bool, bool, bool, std::int64_t>();
        EXPECT_EQ(added, 3);
        EXPECT_EQ(values, (hash_values{"", std::nullopt, "unnamed", "", std::nullopt}));
        EXPECT_TRUE(has_empty_field);
        EXPECT_TRUE(has_empty_value);
        EXPECT_FALSE(has_missing_field);
        EXPECT_EQ(count, 3);

        const auto removed = co_await redis.command("HDEL", key, "missing", "", "", "blank", "missing", "blank");
        EXPECT_EQ(removed.integer(), 2);
        const auto repeated = co_await redis.command("HDEL", key, "missing", "", "blank", "missing");
        EXPECT_EQ(repeated.integer(), 0);
        EXPECT_EQ(co_await redis.hlen(key), 1);
        EXPECT_EQ(co_await redis.hmget(key, "", "keeper", "blank", "keeper"), (hash_values{std::nullopt, "untouched", std::nullopt, "untouched"}));
        EXPECT_EQ(co_await redis.hdel(key, "keeper"), 1);
        EXPECT_FALSE(co_await redis.exists(key));
        EXPECT_EQ(co_await redis.hlen(key), 0);
        EXPECT_EQ(co_await redis.hmget(neighbor, "", "blank", "keeper"), (hash_values{"neighbor", "", "untouched"}));
        EXPECT_EQ(co_await redis.del(key, neighbor), 1);
    });
}

TEST(Ruvia, redis_hash_transaction_replies_convert_stored_numbers) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto key = ruvia::test::isolated_name("ruvia:hash:numeric"sv);
        const auto redis = connected.executor();
        (void)co_await redis.del(key);
        auto transaction = redis.multi();
        transaction.hset(key, "wide", "9223372036854775808", "fraction", "-12.5", "trailing", "42\0suffix"sv, "empty", "");
        transaction.hget(key, "wide").hget(key, "fraction").hget(key, "trailing").hget(key, "missing").hget(key, "empty");
        using ruvia::redis_value;
        const auto [added, wide, fraction, trailing, missing, empty] = co_await std::move(transaction).exec_as<std::int64_t, redis_value, redis_value, redis_value, redis_value, redis_value>();
        EXPECT_EQ(co_await redis.del(key), 1);
        EXPECT_EQ(added, 4);
        EXPECT_EQ(wide.as<std::uint64_t>(), std::optional<std::uint64_t>(std::uint64_t{1} << 63));
        EXPECT_EQ(fraction.as<double>(), std::optional<double>(-12.5));
        EXPECT_EQ(missing.as<std::int64_t>(), std::nullopt);
        EXPECT_EQ(empty.as<std::string>(), std::optional<std::string>(""));
        EXPECT_THROW((void)wide.as<std::int64_t>(), ruvia::conversion_error);
        EXPECT_THROW((void)trailing.as<std::int64_t>(), ruvia::conversion_error);
        EXPECT_THROW((void)empty.as<std::int64_t>(), ruvia::conversion_error);
    });
}

TEST(Ruvia, redis_hash_arithmetic_tracks_one_binary_field_across_transaction_replies) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        using optional_string = std::optional<std::string>;
        using ruvia::redis_value;
        const auto key = ruvia::test::isolated_name("ruvia:hash:arithmetic"sv);
        constexpr auto field = "balance\0cents"sv;
        constexpr auto binary = "value\0suffix\r\n\xff"sv;
        constexpr auto minimum = (std::numeric_limits<std::int64_t>::min)();
        constexpr auto maximum = (std::numeric_limits<std::int64_t>::max)();
        const auto redis = connected.executor();
        (void)co_await redis.del(key);

        EXPECT_EQ(co_await redis.hget(key, field), std::nullopt);
        EXPECT_EQ(co_await redis.hincr_by(key, field, minimum), minimum);
        EXPECT_EQ(co_await redis.hget(key, field), optional_string("-9223372036854775808"));
        EXPECT_EQ(co_await redis.hincr_by(key, field, maximum), -1);
        const auto decimal = co_await redis.command("HINCRBYFLOAT", key, field, "-0.125");
        EXPECT_EQ(decimal.string(), "-1.125");
        EXPECT_EQ(decimal.as<double>(), std::optional<double>(-1.125));
        EXPECT_EQ(co_await redis.hget(key, field), optional_string("-1.125"));

        auto transaction = redis.multi();
        transaction.hdel(key, field).hget(key, field);
        transaction.hset(key, field, "").hget(key, field);
        transaction.hset(key, field, binary).hget(key, field);
        transaction.hdel(key, field).hincr_by(key, field, -9).hget(key, field);
        transaction.command("HINCRBYFLOAT", key, field, "0.75").hget(key, field);
        const auto [removed_numeric, absent, inserted_empty, empty, replaced, bytes, removed_binary, integer, stored_integer, fraction, stored_fraction] =
            co_await std::move(transaction).exec_as<std::int64_t, optional_string, std::int64_t, optional_string, std::int64_t, optional_string, std::int64_t, redis_value, optional_string, redis_value, optional_string>();
        const auto persisted = co_await redis.hmget(key, field, "balance", field);
        EXPECT_EQ(co_await redis.del(key), 1);

        EXPECT_EQ(removed_numeric, 1);
        EXPECT_EQ(absent, std::nullopt);
        EXPECT_EQ(inserted_empty, 1);
        EXPECT_EQ(empty, optional_string(""));
        EXPECT_EQ(replaced, 0);
        EXPECT_EQ(bytes, optional_string(binary));
        EXPECT_EQ(removed_binary, 1);
        EXPECT_EQ(integer.integer(), -9);
        EXPECT_EQ(stored_integer, optional_string("-9"));
        EXPECT_EQ(fraction.string(), "-8.25");
        EXPECT_EQ(fraction.as<double>(), std::optional<double>(-8.25));
        EXPECT_EQ(stored_fraction, optional_string("-8.25"));
        EXPECT_EQ(persisted, (std::vector<optional_string>{"-8.25", std::nullopt, "-8.25"}));
    });
}

TEST(Ruvia, redis_pipeline_decodes_each_set_with_its_own_options_across_binary_payloads) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& connected) -> task<void> {
        const auto redis = connected.executor();
        const auto key = test::isolated_name("ruvia:pipeline:set-options");
        const std::string first(1024, '\0');
        const std::string second(1024, 'b');
        auto batch = redis.pipeline();
        batch.set(key, "seed").set(key, first);
        batch.set(key, second, {.previous_value_ = redis_set_previous_value_policy::return_});
        batch.set(key, "skipped", {.condition_ = redis_set_condition::if_absent, .previous_value_ = redis_set_previous_value_policy::return_});
        const auto results = co_await std::move(batch).exec_each<redis_set_result>();
        EXPECT_EQ(co_await redis.get_del(key), second);
        [&results, &first, &second] {
            ASSERT_EQ(results.size(), 4U);
            EXPECT_TRUE(results[0].applied());
            EXPECT_TRUE(results[1].applied());
            EXPECT_TRUE(results[2].applied());
            EXPECT_EQ(results[2].previous(), first);
            EXPECT_FALSE(results[3].applied());
            EXPECT_EQ(results[3].previous(), second);
        }();
    });
}

std::string_view redis_connections_received(std::string_view stats) {
    constexpr std::string_view field = "\r\ntotal_connections_received:";
    const auto label = stats.find(field);
    if (label == std::string_view::npos) {
        return {};
    }
    const auto value = label + field.size();
    return stats.substr(value, stats.find('\r', value) - value);
}

TEST(Ruvia, redis_transaction_drains_queue_errors_before_reusing_the_connection_for_watch) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& connected) -> task<void> {
        const auto redis = connected.executor();
        const auto key = test::isolated_name("ruvia:transaction:queue-error");
        const auto stats_before = co_await redis.info("stats");
        try {
            // Both raw commands have the wrong arity. The first error must
            // win over the later queue error and EXECABORT.
            (void)co_await redis.multi().set(key, "uncommitted").command("GET").command("SET").get(key).exec();
            ADD_FAILURE() << "expected a queue error";
        } catch (const redis_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::command_failed);
            EXPECT_NE(std::string_view(error.what()).find("reply 2:"), std::string_view::npos);
        }

        const auto committed = co_await redis.in_watched_transaction(key, [&key](redis_watched_transaction& tx) -> task<void> {
            EXPECT_EQ(co_await tx.get(key), std::nullopt);
            auto& queue = tx.queue();
            queue.set(key, std::string(64 * 1024, 'x'));
            EXPECT_THROW(queue.command("MULTI"), std::invalid_argument);
            queue.command("APPEND", key, std::string_view("\0end", 4));
            EXPECT_EQ(queue.size(), 2U);
        });
        EXPECT_TRUE(committed);
        EXPECT_EQ(co_await redis.get_del(key), std::string(64 * 1024, 'x') + std::string("\0end", 4));
        const auto stats_after = co_await redis.info("stats");
        EXPECT_FALSE(redis_connections_received(stats_before).empty());
        EXPECT_EQ(redis_connections_received(stats_after), redis_connections_received(stats_before));
    });
}

TEST(Ruvia, redis_transaction_commits_typed_nil_slots_after_a_peer_write) {
    with_live_redis_commands([](ruvia::redis_client& connected, ruvia::redis_client& connected_peer) -> ruvia::task<void> {
        using optional_string = std::optional<std::string>;
        const auto key = ruvia::test::isolated_name("ruvia:transaction:conditional");
        const auto marker = ruvia::test::isolated_name("ruvia:transaction:marker");
        const auto redis = connected.executor();
        const auto peer = connected_peer.executor();
        (void)co_await redis.del(key, marker);
        const auto stats_before = co_await peer.info("stats");

        // Sequence the competing write between the read and EXEC without
        // leaving connection-local WATCH state in the pool.
        EXPECT_EQ(co_await redis.get(key), std::nullopt);
        EXPECT_TRUE((co_await peer.set(key, "peer")).applied());
        auto transaction = redis.multi();
        transaction.set(key, "stale", {.condition_ = ruvia::redis_set_condition::if_absent}).get(key).get(marker).set(marker, "").get(marker);
        const auto [skipped, current, missing, stored, empty] = co_await std::move(transaction).exec_as<ruvia::redis_set_result, optional_string, optional_string, ruvia::redis_set_result, optional_string>();
        EXPECT_FALSE(skipped.applied());
        EXPECT_EQ(current, optional_string("peer"));
        EXPECT_EQ(missing, std::nullopt);
        EXPECT_TRUE(stored.applied());
        EXPECT_EQ(empty, optional_string(""));
        EXPECT_EQ(co_await peer.get(marker), optional_string(""));

        EXPECT_TRUE((co_await peer.set(key, "next")).applied());
        const auto reused = co_await redis.multi().get(key).get(marker).exec_each<optional_string>();
        EXPECT_EQ(reused, (std::vector<optional_string>{"next", ""}));
        EXPECT_EQ(co_await redis.del(key, marker), 2);

        // The live fixture uses an isolated server with two one-connection
        // pools, so a reconnect would advance this server-side counter.
        const auto stats_after = co_await peer.info("stats");
        EXPECT_FALSE(redis_connections_received(stats_before).empty());
        EXPECT_EQ(redis_connections_received(stats_after), redis_connections_received(stats_before));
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
        server.listen({.address_ = "127.0.0.1", .http_ = port.endpoint().port(), .dispatch_ = ruvia::listener_dispatch::request_stream});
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
        ruvia::task_scope safety(worker);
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

TEST(Ruvia, redis_batch_builders_own_cold_payload_and_reject_reuse) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    ruvia::test::with_connected_redis_client(worker, {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        auto executor = client.executor();
        const auto throws_logic_error = [](auto&& operation) {
            try {
                operation();
            } catch (const std::logic_error&) {
                return true;
            }
            return false;
        };
        {
            auto pipeline = executor.pipeline();
            pipeline.set(std::string(128, 'k'), std::string(128, 'v'));
            std::optional moved(std::move(pipeline));
            EXPECT_TRUE(throws_logic_error([&] {
                pipeline.get("moved");
            }));
            auto cold = std::move(*moved).exec();
            EXPECT_TRUE(throws_logic_error([&] {
                moved->incr_by("used", 1);
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                (void)std::move(*moved).exec();
            }));
            moved.reset();
        }
        {
            auto transaction = executor.multi();
            transaction.set(std::string(128, 'k'), std::string(128, 'v'));
            std::optional moved(std::move(transaction));
            EXPECT_TRUE(throws_logic_error([&] {
                transaction.get("moved");
            }));
            auto cold = std::move(*moved).exec();
            EXPECT_TRUE(throws_logic_error([&] {
                moved->incr_by("used", 1);
            }));
            EXPECT_TRUE(throws_logic_error([&] {
                moved->zadd("used", 1, "member");
            }));
            moved.reset();
        }
        {
            auto pipeline = executor.pipeline();
            auto transaction = executor.multi();
            for (auto args : {std::initializer_list<std::string_view>{"wAtCh", "key"}, {"uNwAtCh"}, {"MULTI"}, {"EXEC"}}) {
                const std::span<const std::string_view> command(args.begin(), args.size());
                EXPECT_THROW((void)executor.command(command), std::invalid_argument);
                EXPECT_THROW(pipeline.command(command), std::invalid_argument);
                EXPECT_THROW(transaction.command(command), std::invalid_argument);
            }
            for (auto word : {"SYNC", "PSYNC", "REPLCONF", "BLPOP", "UNSUBSCRIBE", "PUNSUBSCRIBE", "SUNSUBSCRIBE"}) {
                EXPECT_TRUE(throws_invalid_argument([&] {
                    pipeline.command(word, "key");
                }));
                EXPECT_TRUE(throws_invalid_argument([&] {
                    transaction.command(word, "key");
                }));
            }
            // Infinite scores have a Redis spelling; NaN does not.
            pipeline.zadd("key", std::numeric_limits<double>::infinity(), "member");
            transaction.zadd("key", -std::numeric_limits<double>::infinity(), "member");
            EXPECT_TRUE(throws_invalid_argument([&] {
                pipeline.zadd("key", std::numeric_limits<double>::quiet_NaN(), "member");
            }));
            EXPECT_TRUE(throws_invalid_argument([&] {
                transaction.zadd("key", std::numeric_limits<double>::quiet_NaN(), "member");
            }));
        }
        co_return;
    });
}

TEST(Ruvia, redis_set_expiration_cannot_represent_conflicting_modes) {
    const auto expiring = ruvia::redis_set_expiration::expires_after(std::chrono::milliseconds(1500));
    EXPECT_TRUE(expiring.duration().has_value());
    EXPECT_EQ(expiring.duration()->count(), std::chrono::milliseconds::rep{1500});
    EXPECT_TRUE(!expiring.keeps_existing());

    const auto keep = ruvia::redis_set_expiration::keep_existing();
    EXPECT_TRUE(!keep.duration().has_value());
    EXPECT_TRUE(keep.keeps_existing());

    bool zero_rejected = false;
    try {
        (void)ruvia::redis_set_expiration::expires_after(std::chrono::milliseconds(0));
    } catch (const std::invalid_argument&) {
        zero_rejected = true;
    }
    EXPECT_TRUE(zero_rejected);

    bool negative_rejected = false;
    try {
        (void)ruvia::redis_set_expiration::expires_after(std::chrono::milliseconds(-1));
    } catch (const std::invalid_argument&) {
        negative_rejected = true;
    }
    EXPECT_TRUE(negative_rejected);
}

TEST(Ruvia, redis_expire_rejects_non_positive_ttl_before_io) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    ruvia::test::with_connected_redis_client(worker, {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        auto redis = client.executor();

        bool zero_rejected = false;
        try {
            (void)redis.expire("key", std::chrono::seconds(0));
        } catch (const std::invalid_argument&) {
            zero_rejected = true;
        }
        EXPECT_TRUE(zero_rejected);

        bool negative_rejected = false;
        try {
            (void)redis.expire("key", std::chrono::seconds(-1));
        } catch (const std::invalid_argument&) {
            negative_rejected = true;
        }
        EXPECT_TRUE(negative_rejected);
        co_return;
    });
}

TEST(Ruvia, redis_multi_key_commands_reject_empty_key_spans_before_io) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    ruvia::test::with_connected_redis_client(worker, {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
        auto redis = client.executor();
        const std::span<const std::string_view> no_keys;

        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)redis.mget(no_keys);
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)redis.sinter(no_keys);
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)redis.sunion(no_keys);
        }));
        EXPECT_TRUE(throws_invalid_argument([&] {
            (void)redis.sdiff(no_keys);
        }));
        co_return;
    });
}

// Minimal RESP2 peer: answers each complete command array with the next
// canned reply and records the received arguments.
class scripted_redis_peer final {
public:
    explicit scripted_redis_peer(std::vector<std::string> replies) :
        replies_(std::move(replies)),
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
        return commands_;
    }

    void join() {
        if (thread_.joinable()) {
            thread_.join();
        }
    }

private:
    // Parses one "*N\r\n($len\r\nbytes\r\n)*N" command from the front of input.
    static bool take_command(std::string& input, std::vector<std::string>& args) {
        std::size_t position = 0;
        const auto read_line = [&](char prefix, std::size_t& number) {
            if (position >= input.size() || input[position] != prefix) {
                return false;
            }
            const auto end = input.find("\r\n", position);
            if (end == std::string::npos) {
                return false;
            }
            number = std::stoul(std::string(std::string_view(input).substr(position + 1, end - position - 1)));
            position = end + 2;
            return true;
        };
        std::size_t count = 0;
        if (!read_line('*', count)) {
            return false;
        }
        std::vector<std::string> parsed{};
        for (std::size_t i = 0; i < count; ++i) {
            std::size_t length = 0;
            if (!read_line('$', length) || input.size() < position + length + 2) {
                return false;
            }
            parsed.emplace_back(input, position, length);
            position += length + 2;
        }
        input.erase(0, position);
        args = std::move(parsed);
        return true;
    }

    void serve() {
        asio::ip::tcp::socket socket(io_);
        acceptor_.accept(socket);
        std::error_code nodelay_ec;
        socket.set_option(asio::ip::tcp::no_delay(true), nodelay_ec);
        std::string input{};
        std::array<char, 1024> buffer{};
        std::size_t next_reply = 0;
        for (;;) {
            std::error_code error;
            const auto read = socket.read_some(asio::buffer(buffer), error);
            if (error) {
                return;
            }
            input.append(buffer.data(), read);
            std::vector<std::string> args{};
            while (take_command(input, args)) {
                {
                    std::unique_lock lock(gate_mutex_);
                    gate_cv_.wait(lock, [this] {
                        return !hold_next_;
                    });
                }
                commands_.push_back(args);
                const std::string reply(next_reply < replies_.size() ? replies_[next_reply++] : std::string("-ERR unscripted\r\n"));
                if (reply.empty()) {
                    return;  // A scripted EOF instead of the reply.
                }
                asio::write(socket, asio::buffer(reply), error);
                if (error) {
                    return;
                }
            }
        }
    }

    std::vector<std::string> replies_{};
    std::vector<std::vector<std::string>> commands_{};
    std::mutex gate_mutex_{};
    std::condition_variable gate_cv_{};
    bool hold_next_{false};
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    std::thread thread_;
};

TEST(Ruvia, redis_disconnect_during_auth_is_a_connection_failure) {
    using namespace std::chrono_literals;
    scripted_redis_peer peer({std::string{}});
    ruvia::event_loop_pool pool({.loop_count_ = 1});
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

template <typename result_type, typename check_type>
void check_redis_result_moves(const result_type& original, const result_type& seed, check_type check) {
    if constexpr (std::is_copy_constructible_v<result_type>) {
        auto input = original;
        auto destination = seed;
        destination = std::move(input);
        check(destination);
        const result_type moved(std::move(destination));
        check(moved);
    }
}

[[nodiscard]] std::string redis_bulk_reply(std::string_view value) {
    return "$" + std::string(std::to_string(value.size())) + "\r\n" + std::string(value) + "\r\n";
}

TEST(Ruvia, redis_raw_stream_reads_accept_size_limits_and_reordered_group) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    const std::string stream_reply = "*1\r\n*2\r\n$6\r\nstream\r\n*1\r\n*2\r\n$3\r\n1-0\r\n*2\r\n$5\r\nfield\r\n$5\r\nvalue\r\n";
    scripted_redis_peer peer({stream_reply, stream_reply, "+PONG\r\n"});
    ruvia::redis_config config{.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    ruvia::redis_client client(worker.loop(), config);
    ruvia::test::drive_backend_client(worker, client, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto check_entry = [](const ruvia::redis_value& reply) {
            const auto streams = reply.array();
            ASSERT_EQ(streams.size(), 1U);
            const auto stream = streams.front().array();
            ASSERT_EQ(stream.size(), 2U);
            EXPECT_EQ(stream[0].string(), "stream");
            const auto entries = stream[1].array();
            ASSERT_EQ(entries.size(), 1U);
            const auto entry = entries.front().array();
            ASSERT_EQ(entry.size(), 2U);
            EXPECT_EQ(entry[0].string(), "1-0");
            EXPECT_EQ(entry[1].array()[1].string(), "value");
        };
        const auto direct = co_await redis.command("XREAD", "MAXCOUNT", "1", "MAXSIZE", "100", "STREAMS", "stream", "0");
        check_entry(direct);
        // GROUP's two names are data, even when they spell option tokens.
        const auto pipelined = co_await redis.pipeline().command("XREADGROUP", "MAXCOUNT", "1", "GROUP", "BLOCK", "STREAMS", "MAXSIZE", "100", "STREAMS", "stream", "0").ping().exec();
        EXPECT_EQ(pipelined.size(), 2U);
        if (pipelined.size() == 2U) {
            check_entry(pipelined[0]);
            EXPECT_EQ(pipelined[1].string(), "PONG");
        }
    });
}

TEST(Ruvia, redis_rejected_multi_does_not_send_transaction_body) {
    using namespace std::chrono_literals;
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    scripted_redis_peer peer({"-NOPERM MULTI is not permitted\r\n", "+OK\r\n", "-ERR EXEC without MULTI\r\n"});
    ruvia::redis_config config{.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .command_timeout_ = 2s};
    ruvia::redis_client client(worker.loop(), config);
    ruvia::test::drive_backend_client(worker, client, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        bool rejected = false;
        try {
            (void)co_await redis.multi().set("key", "value").exec();
        } catch (const ruvia::redis_error& error) {
            EXPECT_EQ(error.code(), ruvia::backend_error_code::command_failed);
            EXPECT_TRUE(std::string_view(error.what()).find("NOPERM MULTI") != std::string_view::npos);
            rejected = true;
        }
        EXPECT_TRUE(rejected);
    });
    peer.join();
    const std::vector<std::vector<std::string>> expected{{"MULTI"}};
    EXPECT_EQ(peer.commands(), expected);
}

TEST(Ruvia, redis_typed_commands_preserve_arguments_across_direct_pipeline_and_transaction) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    const std::vector<std::string> command_replies({std::string(":1\r\n"), std::string(":2\r\n"), std::string("*1\r\n$5\r\nentry\r\n"), std::string(":1\r\n"), std::string("*1\r\n$6\r\nmember\r\n")});
    auto replies = decltype(command_replies)(command_replies);
    replies.insert(replies.end(), command_replies.begin(), command_replies.end());
    replies.emplace_back("+OK\r\n");
    replies.insert(replies.end(), 5, std::string("+QUEUED\r\n"));
    std::string executed("*5\r\n");
    for (const auto& reply : command_replies) {
        executed.append(reply);
    }
    replies.push_back(std::move(executed));
    scripted_redis_peer peer(std::move(replies));
    ruvia::redis_config config{.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    ruvia::redis_client client(worker.loop(), config);
    const std::string key("key\0binary", 10);
    const std::string member("member\0value", 12);
    constexpr auto minimum = std::numeric_limits<std::int64_t>::min();
    constexpr auto maximum = std::numeric_limits<std::int64_t>::max();
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        EXPECT_EQ(co_await redis.incr_by(key, minimum), std::int64_t{1});
        EXPECT_EQ(co_await redis.decr_by(key, maximum), std::int64_t{2});
        const auto list = co_await redis.lrange(key, minimum, maximum);
        EXPECT_EQ(list.size(), std::size_t{1});
        EXPECT_EQ(co_await redis.zadd(key, -std::numeric_limits<double>::infinity(), member), std::int64_t{1});
        const auto sorted = co_await redis.zrange(key, maximum, minimum);
        EXPECT_EQ(sorted.size(), std::size_t{1});

        const auto append = [&](auto& batch) {
            batch.incr_by(key, minimum).decr_by(key, maximum).lrange(key, minimum, maximum).zadd(key, -std::numeric_limits<double>::infinity(), member).zrange(key, maximum, minimum);
        };
        auto pipeline = redis.pipeline();
        append(pipeline);
        const auto pipelined = co_await std::move(pipeline).exec();
        EXPECT_EQ(pipelined.size(), std::size_t{5});
        auto transaction = redis.multi();
        append(transaction);
        const auto transacted = co_await std::move(transaction).exec();
        EXPECT_EQ(transacted.size(), std::size_t{5});
        for (const auto* results : {&pipelined, &transacted}) {
            if (results->size() != 5) {
                continue;
            }
            EXPECT_EQ((*results)[0].integer(), std::int64_t{1});
            EXPECT_EQ((*results)[1].integer(), std::int64_t{2});
            const auto entries = (*results)[2].array();
            EXPECT_EQ(entries.size(), std::size_t{1});
            if (!entries.empty()) {
                EXPECT_EQ(entries[0].string(), std::string_view("entry"));
            }
            EXPECT_EQ((*results)[3].integer(), std::int64_t{1});
            const auto members = (*results)[4].array();
            EXPECT_EQ(members.size(), std::size_t{1});
            if (!members.empty()) {
                EXPECT_EQ(members[0].string(), std::string_view("member"));
            }
        }
    });
    peer.join();
    const std::vector<std::vector<std::string>> expected({std::vector<std::string>({std::string("INCRBY"), std::string(key), std::string("-9223372036854775808")}), std::vector<std::string>({std::string("DECRBY"), std::string(key), std::string("9223372036854775807")}), std::vector<std::string>({std::string("LRANGE"), std::string(key), std::string("-9223372036854775808"), std::string("9223372036854775807")}), std::vector<std::string>({std::string("ZADD"), std::string(key), std::string("-inf"), std::string(member)}), std::vector<std::string>({std::string("ZRANGE"), std::string(key), std::string("9223372036854775807"), std::string("-9223372036854775808")})});
    auto all = decltype(expected)(expected);
    all.insert(all.end(), expected.begin(), expected.end());
    all.push_back(std::vector<std::string>({std::string("MULTI")}));
    all.insert(all.end(), expected.begin(), expected.end());
    all.push_back(std::vector<std::string>({std::string("EXEC")}));
    EXPECT_TRUE(peer.commands() == all);
}

// Batches carry the whole typed command table, not a hand-picked subset: these
// commands once existed only on the executor.
TEST(Ruvia, redis_batches_queue_the_full_typed_command_table) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    const std::vector<std::string> command_replies({std::string("*2\r\n$1\r\nv\r\n$-1\r\n"), std::string(":1\r\n"), std::string("*1\r\n$1\r\nf\r\n"), std::string("$1\r\nx\r\n")});
    auto replies = decltype(command_replies)(command_replies);
    replies.emplace_back("+OK\r\n");
    replies.insert(replies.end(), 4, std::string("+QUEUED\r\n"));
    std::string executed("*4\r\n");
    for (const auto& reply : command_replies) {
        executed.append(reply);
    }
    replies.push_back(std::move(executed));
    scripted_redis_peer peer(std::move(replies));
    ruvia::redis_config config{.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    ruvia::redis_client client(worker.loop(), config);
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto pipelined = co_await redis.pipeline().mget("a", "b").expire("a", std::chrono::seconds(30)).hmget("h", "f").lindex("l", -1).exec();
        const auto transacted = co_await redis.multi().mget("a", "b").expire("a", std::chrono::seconds(30)).hmget("h", "f").lindex("l", -1).exec();
        for (const auto* results : {&pipelined, &transacted}) {
            EXPECT_EQ(results->size(), std::size_t{4});
            if (results->size() != 4) {
                continue;
            }
            const auto values = (*results)[0].array();
            EXPECT_TRUE(values.size() == 2 && values[0].string() == "v" && values[1].is_null());
            EXPECT_EQ((*results)[1].integer(), std::int64_t{1});
            EXPECT_EQ((*results)[2].array().size(), std::size_t{1});
            EXPECT_EQ((*results)[3].string(), std::string_view("x"));
        }
    });
    peer.join();
    const std::vector<std::vector<std::string>> expected({std::vector<std::string>({std::string("MGET"), std::string("a"), std::string("b")}), std::vector<std::string>({std::string("EXPIRE"), std::string("a"), std::string("30")}), std::vector<std::string>({std::string("HMGET"), std::string("h"), std::string("f")}), std::vector<std::string>({std::string("LINDEX"), std::string("l"), std::string("-1")})});
    auto all = decltype(expected)(expected);
    all.push_back(std::vector<std::string>({std::string("MULTI")}));
    all.insert(all.end(), expected.begin(), expected.end());
    all.push_back(std::vector<std::string>({std::string("EXEC")}));
    EXPECT_TRUE(peer.commands() == all);
}

TEST(Ruvia, redis_pipeline_and_transaction_preserve_nil_empty_and_error_reply_slots) {
    const std::array<std::string_view, 7> replies_before_increment{
        "+OK\r\n",
        "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n",
        "$-1\r\n",
        "+OK\r\n",
        "$0\r\n\r\n",
        "*0\r\n",
        "*3\r\n$0\r\n\r\n$-1\r\n$5\r\nvalue\r\n",
    };
    std::vector<std::string> wire(replies_before_increment.begin(), replies_before_increment.end());
    wire.emplace_back(":1\r\n");
    wire.emplace_back("$1\r\n1\r\n");
    wire.emplace_back("+OK\r\n");
    wire.insert(wire.end(), replies_before_increment.size() + 1, "+QUEUED\r\n");
    std::string executed("*8\r\n");
    for (const auto reply : replies_before_increment) {
        executed.append(reply);
    }
    executed.append(":2\r\n");
    wire.push_back(std::move(executed));
    wire.emplace_back("$1\r\n2\r\n");

    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    scripted_redis_peer peer(std::move(wire));
    ruvia::redis_client client(worker.loop(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    ruvia::test::drive_backend_client(worker, client, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto check_batch = [&redis](auto batch, const char* mode, std::int64_t expected_increment) -> ruvia::task<void> {
            const auto replies = co_await std::move(batch).set("key", "value").hget("key", "field").get("missing").set("empty", "").get("empty").lrange("missing", 0, -1).mget("empty", "missing", "key").incr("counter").exec();
            [&] {
                SCOPED_TRACE(mode);
                ASSERT_EQ(replies.size(), 8U);
                EXPECT_EQ(replies[0].string(), "OK");
                ASSERT_TRUE(replies[1].is_error());
                EXPECT_TRUE(replies[1].error().starts_with("WRONGTYPE "));
                EXPECT_TRUE(replies[2].is_null());
                EXPECT_EQ(replies[3].string(), "OK");
                EXPECT_TRUE(replies[4].is_string() && replies[4].string().empty());
                EXPECT_TRUE(replies[5].is_array() && replies[5].array().empty());
                ASSERT_TRUE(replies[6].is_array());
                const auto values = replies[6].array();
                ASSERT_EQ(values.size(), 3U);
                EXPECT_TRUE(values[0].is_string() && values[0].string().empty());
                EXPECT_TRUE(values[1].is_null());
                EXPECT_EQ(values[2].string(), "value");
                EXPECT_EQ(replies[7].integer(), expected_increment);
            }();
            EXPECT_EQ(co_await redis.get("counter"), std::optional<std::string>(std::to_string(expected_increment)));
        };
        co_await check_batch(redis.pipeline(), "pipeline", 1);
        co_await check_batch(redis.multi(), "transaction", 2);
    });
}

TEST(Ruvia, redis_sorted_set_replies_and_arguments_round_trip_infinite_scores) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    scripted_redis_peer peer(std::vector<std::string>({
        std::string(":1\r\n"),
        std::string("$3\r\ninf\r\n"),
        std::string("$4\r\n-inf\r\n"),
        std::string("*4\r\n$1\r\na\r\n$4\r\n-inf\r\n$1\r\nb\r\n$3\r\ninf\r\n"),
        std::string(":2\r\n"),
        std::string("$3\r\nnan\r\n"),
        std::string("$5\r\n1e999\r\n"),
    }));
    ruvia::redis_config config;
    config.host_ = "127.0.0.1";
    config.port_ = peer.port();
    config.pool_size_per_worker_ = 1;
    config.tls_ = {.mode_ = ruvia::client_tls_mode::disabled};
    ruvia::redis_client client(worker.loop(), config);
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        auto redis = connected.executor();
        constexpr auto infinity = std::numeric_limits<double>::infinity();
        EXPECT_EQ(co_await redis.zadd("scores", infinity, "b"), std::int64_t{1});

        const auto positive = co_await redis.zscore("scores", "b");
        EXPECT_TRUE(positive.has_value() && *positive == infinity);
        const auto negative = co_await redis.zscore("scores", "a");
        EXPECT_TRUE(negative.has_value() && *negative == -infinity);

        const auto ranked = co_await redis.zrange_with_scores("scores", 0, -1);
        EXPECT_EQ(ranked.size(), std::size_t{2});
        if (ranked.size() == 2) {
            EXPECT_TRUE(ranked[0].score() == -infinity);
            EXPECT_TRUE(ranked[1].score() == infinity);
        }

        EXPECT_EQ(co_await redis.zcount("scores", -infinity, infinity), std::int64_t{2});

        const auto not_a_number = co_await redis.zscore("scores", "nan");
        EXPECT_TRUE(not_a_number.has_value() && std::isnan(*not_a_number));

        // Only the exact Redis spellings are non-finite; overflowing
        // decimals remain protocol errors.
        bool rejected = false;
        try {
            (void)co_await redis.zscore("scores", "overflow");
        } catch (const ruvia::redis_error& error) {
            rejected = error.code() == ruvia::backend_error_code::protocol_error;
        }
        EXPECT_TRUE(rejected);
    });
    peer.join();
    const auto& commands = peer.commands();
    EXPECT_EQ(commands.size(), std::size_t{7});
    if (commands.size() == 7) {
        EXPECT_TRUE(commands[0] == (std::vector<std::string>({std::string("ZADD"), std::string("scores"), std::string("+inf"), std::string("b")})));
        EXPECT_TRUE(commands[4] == (std::vector<std::string>({std::string("ZCOUNT"), std::string("scores"), std::string("-inf"), std::string("+inf")})));
    }
}

TEST(Ruvia, redis_composite_results_own_nested_storage_across_moves) {
    const std::string stream_name(120, 's');
    const std::string field_name(128, 'f');
    const std::string field_value(256, 'v');
    const std::string key_name(128, 'k');
    const std::string member_name(128, 'm');
    const auto bulk_field = redis_bulk_reply(field_name);
    const auto bulk_value = redis_bulk_reply(field_value);
    const auto group_reply = "*2\r\n*2\r\n" + redis_bulk_reply(stream_name) + std::string("*2\r\n*2\r\n$3\r\n1-0\r\n*2\r\n") + bulk_field + bulk_value + "*2\r\n$3\r\n2-0\r\n$-1\r\n*2\r\n$4\r\nseed\r\n*1\r\n*2\r\n$3\r\n3-0\r\n*0\r\n";
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    scripted_redis_peer peer(std::vector<std::string>({
        std::string("*2\r\n*1\r\n") + bulk_value + ":42\r\n",
        std::string(":7\r\n"),
        std::string(group_reply),
        std::string("*0\r\n"),
        std::string("*2\r\n$2\r\n12\r\n*2\r\n" + redis_bulk_reply(key_name) + "$6\r\nsecond\r\n"),
        std::string("*2\r\n$1\r\n0\r\n*0\r\n"),
        std::string("*2\r\n$1\r\n0\r\n*2\r\n") + bulk_field + bulk_value,
        std::string("*2\r\n$1\r\n5\r\n*2\r\n" + redis_bulk_reply(std::string(120, 'x')) + redis_bulk_reply(std::string(120, 'y'))),
        std::string("*2\r\n$1\r\n9\r\n*2\r\n" + redis_bulk_reply(member_name) + "$3\r\n1.5\r\n"),
        std::string("*2\r\n$1\r\n0\r\n*2\r\n" + redis_bulk_reply(std::string(120, 'z')) + "$3\r\n2.5\r\n"),
    }));
    ruvia::redis_config config;
    config.host_ = "127.0.0.1";
    config.port_ = peer.port();
    config.pool_size_per_worker_ = 1;
    config.tls_ = {.mode_ = ruvia::client_tls_mode::disabled};
    ruvia::redis_client client(worker.loop(), config);
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        auto redis = connected.executor();
        const auto value = co_await redis.command("TEST", "nested");
        const auto value_seed = co_await redis.command("TEST", "integer");
        const std::array streams{ruvia::redis_stream_read_view{.stream_ = stream_name, .id_ = "0"}};
        auto grouped = co_await redis.xread_group("group", "consumer", streams);
        auto group_seed = co_await redis.xread_group("group", "consumer", streams);
        auto scanned = co_await redis.scan();
        auto scan_seed = co_await redis.scan();
        auto hashed = co_await redis.hscan("hash");
        auto hash_seed = co_await redis.hscan("hash");
        auto scored = co_await redis.zscan("scores");
        auto score_seed = co_await redis.zscan("scores");
        EXPECT_TRUE(group_seed.has_value());
        if (!grouped || !group_seed || grouped->size() != 2 || (*grouped)[0].entries().size() != 2) {
            co_return;
        }

        const auto check_fields = [&](std::span<const ruvia::redis_key_value> fields) {
            EXPECT_EQ(fields.size(), std::size_t{1});
            if (fields.size() == 1) {
                EXPECT_EQ(fields[0].key(), std::string_view(field_name));
                EXPECT_EQ(fields[0].value(), std::string_view(field_value));
            }
        };
        const auto check_entry = [&](const ruvia::redis_stream_entry& entry) {
            EXPECT_EQ(entry.id(), std::string_view("1-0"));
            check_fields(entry.fields());
        };
        const auto check_stream = [&](const ruvia::redis_stream_read_result& stream) {
            EXPECT_EQ(stream.stream(), std::string_view(stream_name));
            EXPECT_EQ(stream.entries().size(), std::size_t{2});
            if (stream.entries().size() == 2) {
                check_entry(stream.entries()[0]);
                EXPECT_EQ(stream.entries()[1].id(), std::string_view("2-0"));
                EXPECT_TRUE(stream.entries()[1].fields().empty());
            }
        };
        {
            check_redis_result_moves(value, value_seed, [&](const ruvia::redis_value& result) {
                EXPECT_TRUE(result.kind() == ruvia::redis_value::kind_type::array);
                EXPECT_EQ(result.array().size(), std::size_t{2});
                if (result.array().size() == 2) {
                    EXPECT_EQ(result.array()[0].array().size(), std::size_t{1});
                    if (result.array()[0].array().size() == 1) {
                        EXPECT_EQ(result.array()[0].array()[0].string(), std::string_view(field_value));
                    }
                    EXPECT_EQ(result.array()[1].integer(), std::int64_t{42});
                }
            });
            const auto& stream = (*grouped)[0];
            check_redis_result_moves(stream.entries()[0], stream.entries()[1], check_entry);
            check_redis_result_moves(stream, (*grouped)[1], check_stream);
            if (hashed.entries().size() == 1 && hash_seed.entries().size() == 1) {
                check_redis_result_moves(hashed.entries()[0], hash_seed.entries()[0], [&](const ruvia::redis_key_value& kv) {
                    EXPECT_EQ(kv.key(), std::string_view(field_name));
                    EXPECT_EQ(kv.value(), std::string_view(field_value));
                });
            }
            if (scored.entries().size() == 1 && score_seed.entries().size() == 1) {
                check_redis_result_moves(scored.entries()[0], score_seed.entries()[0], [&](const ruvia::redis_scored_value& sv) {
                    EXPECT_EQ(sv.value(), std::string_view(member_name));
                    EXPECT_EQ(sv.score(), 1.5);
                });
            }
        }
        static_assert(!std::is_copy_constructible_v<ruvia::redis_scan_result>);
        static_assert(!std::is_copy_assignable_v<ruvia::redis_scan_result>);
        static_assert(!std::is_copy_constructible_v<ruvia::redis_hscan_result>);
        static_assert(!std::is_copy_assignable_v<ruvia::redis_hscan_result>);
        static_assert(!std::is_copy_constructible_v<ruvia::redis_zscan_result>);
        static_assert(!std::is_copy_assignable_v<ruvia::redis_zscan_result>);

        *group_seed = std::move(*grouped);
        EXPECT_EQ(group_seed->size(), std::size_t{2});
        if (group_seed->size() == 2) {
            check_stream((*group_seed)[0]);
            EXPECT_EQ((*group_seed)[1].stream(), std::string_view("seed"));
            EXPECT_EQ((*group_seed)[1].entries().size(), std::size_t{1});
        }
        const auto expected_scan_cursor = scanned.next_cursor();
        scan_seed = std::move(scanned);
        EXPECT_TRUE(!scan_seed.done());
        EXPECT_EQ(scan_seed.next_cursor(), expected_scan_cursor);
        EXPECT_EQ(scan_seed.entries().size(), std::size_t{2});
        if (scan_seed.entries().size() == 2) {
            EXPECT_EQ(std::string_view(scan_seed.entries()[0]), std::string_view(key_name));
            EXPECT_EQ(std::string_view(scan_seed.entries()[1]), std::string_view("second"));
        }
        const auto expected_hash_cursor = hashed.next_cursor();
        hash_seed = std::move(hashed);
        EXPECT_TRUE(hash_seed.done());
        EXPECT_EQ(hash_seed.next_cursor(), expected_hash_cursor);
        check_fields(hash_seed.entries());

        const auto expected_score_cursor = scored.next_cursor();
        score_seed = std::move(scored);
        EXPECT_TRUE(!score_seed.done());
        EXPECT_EQ(score_seed.next_cursor(), expected_score_cursor);
        EXPECT_EQ(score_seed.entries().size(), std::size_t{1});
        if (score_seed.entries().size() == 1) {
            EXPECT_EQ(score_seed.entries()[0].value(), std::string_view(member_name));
            EXPECT_EQ(score_seed.entries()[0].score(), 1.5);
        }
    });
    peer.join();
}

TEST(Ruvia, redis_string_array_replies_reject_nil_elements) {
    // LRANGE positions and set members are never nil; dropping one would
    // silently shorten or shift the result.
    scripted_redis_peer peer(std::vector<std::string>({std::string("*3\r\n$1\r\na\r\n$-1\r\n$1\r\nc\r\n"), std::string("*1\r\n$-1\r\n"), std::string("*2\r\n$1\r\n0\r\n*1\r\n$-1\r\n"), std::string("$1\r\nv\r\n")}));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_client client(worker.loop(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        auto redis = connected.executor();
        const auto rejects_protocol = [&](auto&& operation) -> ruvia::task<void> {
            bool rejected = false;
            try {
                (void)co_await std::move(operation);
            } catch (const ruvia::redis_error& error) {
                rejected = error.code() == ruvia::backend_error_code::protocol_error;
            }
            EXPECT_TRUE(rejected);
        };
        co_await rejects_protocol(redis.lrange("list", 0, -1));
        co_await rejects_protocol(redis.smembers("set"));
        co_await rejects_protocol(redis.scan());
        // The complete reply was consumed, so the connection stays in step.
        const auto value = co_await redis.get("key");
        EXPECT_TRUE(value && *value == "v");
    });
    peer.join();
}

TEST(Ruvia, redis_set_result_copy_and_assignment_preserve_previous_value) {
    std::string text(4096, 'v');
    text[17] = '\0';
    scripted_redis_peer peer(std::vector<std::string>{redis_bulk_reply(text), "$0\r\n\r\n", "$-1\r\n"});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_client client(worker.loop(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        auto redis = connected.executor();
        const ruvia::redis_set_options return_previous{.condition_ = ruvia::redis_set_condition::if_absent, .previous_value_ = ruvia::redis_set_previous_value_policy::return_};
        const auto with_text = co_await redis.set("key", "replacement", return_previous);
        const auto empty_text = co_await redis.set("key", "replacement", return_previous);
        const auto absent = co_await redis.set("key", "replacement", return_previous);

        const ruvia::redis_set_result copied(with_text);
        EXPECT_FALSE(copied.applied());
        EXPECT_TRUE(copied.previous().has_value());
        if (copied.previous().has_value()) {
            EXPECT_EQ(*copied.previous(), std::string_view(text));
        }

        auto target = absent;
        EXPECT_TRUE(target.applied());
        EXPECT_FALSE(target.previous().has_value());
        target = with_text;
        EXPECT_TRUE(target.previous().has_value());
        if (target.previous().has_value()) {
            EXPECT_EQ(*target.previous(), std::string_view(text));
        }
        target = empty_text;
        EXPECT_TRUE(target.previous().has_value());
        if (target.previous().has_value()) {
            EXPECT_TRUE(target.previous()->empty());
        }
        auto movable = with_text;
        target = std::move(movable);
        EXPECT_TRUE(target.previous().has_value());
        if (target.previous().has_value()) {
            EXPECT_EQ(*target.previous(), std::string_view(text));
        }
    });
    peer.join();
}

TEST(Ruvia, redis_typed_replies_retain_binary_payloads_and_recover_from_invalid_shapes) {
    std::string key(128, 'k');
    std::string payload(64 * 1024 + 1, 'v');
    key[17] = '\0';
    payload[2048] = '\0';
    const std::string_view expected_key(key);
    const std::string_view expected_payload(payload);
    const auto bulk_key = redis_bulk_reply(key);
    const auto bulk_payload = redis_bulk_reply(payload);
    const auto array = [](std::initializer_list<std::string_view> items) {
        std::string result("*" + std::string(std::to_string(items.size())) + "\r\n");
        for (const auto& item : items) {
            result.append(item);
        }
        return result;
    };
    const auto fields = array({bulk_key, bulk_payload});
    const auto scored = array({bulk_key, redis_bulk_reply("1.5")});
    const auto scan = [&](const std::string& values) {
        return array({redis_bulk_reply("0"), values});
    };
    const auto stream = [&](const std::string& values) {
        return array({array({bulk_key, array({array({redis_bulk_reply("1-0"), values})})})});
    };
    scripted_redis_peer peer(std::vector<std::string>({std::string(bulk_payload), std::string(bulk_payload), std::string(bulk_payload), std::string(array({bulk_payload, "$-1\r\n", "$0\r\n\r\n"})), std::string(array({bulk_payload, bulk_key})), std::string(fields), std::string(scored), std::string(scan(array({bulk_key, bulk_payload}))), std::string(scan(fields)), std::string(scan(scored)), std::string(stream(fields)), std::string(array({bulk_payload, ":1\r\n"})), std::string(scan(array({bulk_key}))), std::string(stream(array({bulk_key}))), std::string(bulk_payload), std::string(":1\r\n"), std::string("$-1\r\n")}));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_client client(worker.loop(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        auto redis = connected.executor();
        const auto scalar = co_await redis.get(key);
        const auto status = co_await redis.ping(payload);
        const auto previous = co_await redis.set(key, "new", {.previous_value_ = ruvia::redis_set_previous_value_policy::return_});
        const std::array<std::string_view, 3> keys{key, "missing", "empty"};
        const auto optional_values = co_await redis.mget(keys);
        const auto list = co_await redis.lrange(key, 0, -1);
        const auto hash = co_await redis.hget_all(key);
        const auto sorted = co_await redis.zrange_with_scores(key, 0, -1);
        const auto scanned = co_await redis.scan();
        const auto hash_scan = co_await redis.hscan(key);
        const auto sorted_scan = co_await redis.zscan(key);
        const std::array streams{ruvia::redis_stream_read_view{.stream_ = key, .id_ = ">"}};
        const auto grouped = co_await redis.xread_group("group", "consumer", streams);
        const auto rejects_protocol = [&](auto&& operation) -> ruvia::task<void> {
            bool rejected = false;
            try {
                (void)co_await std::move(operation);
            } catch (const ruvia::redis_error& error) {
                rejected = error.code() == ruvia::backend_error_code::protocol_error;
            }
            EXPECT_TRUE(rejected);
        };
        co_await rejects_protocol(redis.lrange(key, 0, -1));
        co_await rejects_protocol(redis.hscan(key));
        co_await rejects_protocol(redis.xread_group("group", "consumer", streams));
        const auto after_errors = co_await redis.get(key);
        co_await rejects_protocol(redis.get(key));
        EXPECT_TRUE(!(co_await redis.get("missing")));

        EXPECT_TRUE(scalar && *scalar == expected_payload);
        EXPECT_EQ(status, expected_payload);
        EXPECT_TRUE(previous.applied() && previous.previous() && *previous.previous() == expected_payload);
        EXPECT_EQ(optional_values.size(), std::size_t{3});
        if (optional_values.size() == 3) {
            EXPECT_TRUE(optional_values[0] && *optional_values[0] == expected_payload);
            EXPECT_TRUE(!optional_values[1]);
            EXPECT_TRUE(optional_values[2] && optional_values[2]->empty());
        }
        EXPECT_EQ(list.size(), std::size_t{2});
        if (list.size() == 2) {
            EXPECT_TRUE(list[0] == expected_payload && list[1] == expected_key);
        }
        const auto check_fields = [&](std::span<const ruvia::redis_key_value> values) {
            EXPECT_EQ(values.size(), std::size_t{1});
            if (values.size() == 1) {
                EXPECT_TRUE(values[0].key() == expected_key && values[0].value() == expected_payload);
            }
        };
        const auto check_scores = [&](std::span<const ruvia::redis_scored_value> values) {
            EXPECT_EQ(values.size(), std::size_t{1});
            if (values.size() == 1) {
                EXPECT_TRUE(values[0].value() == expected_key && values[0].score() == 1.5);
            }
        };
        check_fields(hash);
        check_fields(hash_scan.entries());
        check_scores(sorted);
        check_scores(sorted_scan.entries());
        EXPECT_TRUE(scanned.done() && hash_scan.done() && sorted_scan.done());
        EXPECT_EQ(scanned.entries().size(), std::size_t{2});
        if (scanned.entries().size() == 2) {
            EXPECT_TRUE(scanned.entries()[0] == expected_key && scanned.entries()[1] == expected_payload);
        }
        EXPECT_TRUE(grouped && grouped->size() == 1);
        if (grouped && grouped->size() == 1) {
            const auto& result = (*grouped)[0];
            EXPECT_TRUE(result.stream() == expected_key && result.entries().size() == 1);
            if (result.entries().size() == 1) {
                EXPECT_EQ(result.entries()[0].id(), std::string_view("1-0"));
                check_fields(result.entries()[0].fields());
            }
        }
        EXPECT_TRUE(after_errors && *after_errors == expected_payload);
    });
    peer.join();
}

TEST(Ruvia, redis_resp_values_preserve_mixed_nested_array_across_reads) {
    const std::string_view binary("a\0\r\nb", 5);
    // A first bulk value larger than a transport read leaves its enclosing
    // array incomplete; siblings and nested arrays follow in the same reply.
    std::string payload(24 * 1024, 'x');
    payload.replace(8190, binary.size(), binary);
    scripted_redis_peer peer({
        "*3\r\n" + redis_bulk_reply(payload) + "*4\r\n$-1\r\n" + redis_bulk_reply(binary) + ":-9223372036854775808\r\n*0\r\n$0\r\n\r\n",
        "+PONG\r\n",
    });
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_client client(worker.loop(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    std::optional<ruvia::redis_value> retained;
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        auto redis = connected.executor();
        retained.emplace(co_await redis.command("EVAL", "return {ARGV[1], {false, ARGV[2], -9223372036854775808, {}}, ''}", "0", payload, binary));
        co_await redis.ping();
    });
    peer.join();
    ASSERT_TRUE(retained && retained->is_array());
    const auto root = retained->array();
    ASSERT_EQ(root.size(), std::size_t{3});
    EXPECT_EQ(root[0].string(), std::string_view(payload));
    ASSERT_TRUE(root[1].is_array());
    const auto nested = root[1].array();
    ASSERT_EQ(nested.size(), std::size_t{4});
    EXPECT_TRUE(nested[0].is_null());
    EXPECT_EQ(nested[1].string(), binary);
    EXPECT_EQ(nested[2].integer(), std::numeric_limits<std::int64_t>::min());
    EXPECT_TRUE(nested[3].is_array() && nested[3].array().empty());
    EXPECT_TRUE(root[2].is_string() && root[2].string().empty());
}

}  // namespace redis_client_test

namespace redis_subscription_tests {

[[nodiscard]] std::string bulk(std::string_view value) {
    return "$" + std::string(std::to_string(value.size())) + "\r\n" + std::string(value) + "\r\n";
}

[[nodiscard]] std::string push(std::string_view kind, std::string_view name, std::size_t count) {
    return "*3\r\n" + bulk(kind) + bulk(name) + ":" + std::string(std::to_string(count)) + "\r\n";
}

// Whether the peer answers PING: a deaf peer still receives and counts it.
enum class ping_policy : bool { answer,
    ignore };

// Deterministic RESP Pub/Sub peer. Every session runs on the peer's own
// thread; PUBLISH from any session fans out to the sessions subscribed to the
// channel or to a matching "prefix*" pattern and replies with that count.
// PING is answered like Redis: ["pong", ""] while subscribed, +PONG otherwise.
class pubsub_peer final {
public:
    explicit pubsub_peer(ping_policy ping = ping_policy::answer) :
        ping_(ping),
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        port_(acceptor_.local_endpoint().port()),
        work_(asio::make_work_guard(io_)),
        done_(asio::co_spawn(io_, accept_loop(), asio::use_future)),
        thread_([this] {
            io_.run();
        }) {}

    ~pubsub_peer() {
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            for (auto& session : sessions_) {
                session->socket_.close(ignored);
            }
            unsubscribe_read_gate_.cancel();
            work_.reset();
        });
        thread_.join();
        try {
            done_.get();
        } catch (const std::system_error&) {
        }
    }

    [[nodiscard]] ruvia::redis_config config() const {
        return {.host_ = "127.0.0.1", .port_ = port_, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(2), .command_timeout_ = std::chrono::seconds(2)};
    }

    [[nodiscard]] std::size_t pings() const noexcept {
        return pings_.load();
    }

    // Gate the next command's read on a connection that has just unsubscribed.
    // Updating the expiry also handles release before the peer enters the wait.
    void hold_reads_after_unsubscribe() {
        asio::post(io_, [this] {
            unsubscribe_read_gate_.expires_at(asio::steady_timer::time_point::max());
        });
    }

    void release_reads_after_unsubscribe() {
        asio::post(io_, [this] {
            unsubscribe_read_gate_.expires_at(asio::steady_timer::time_point::min());
        });
    }

private:
    struct session final {
        explicit session(asio::io_context& io) :
            socket_(io) {}

        asio::ip::tcp::socket socket_;
        asio::streambuf buffer_;
        std::set<std::string> channels_{};
        std::set<std::string> patterns_{};
    };

    asio::awaitable<std::string> line(session& current) {
        co_await asio::async_read_until(current.socket_, current.buffer_, "\r\n", asio::use_awaitable);
        std::istream input(&current.buffer_);
        std::string value{};
        std::getline(input, value);
        value.pop_back();
        co_return value;
    }

    asio::awaitable<std::vector<std::string>> command(session& current) {
        const auto header_value = co_await line(current);
        const auto count = std::stoi(std::string(std::string_view(header_value).substr(1)));
        std::vector<std::string> args{};
        for (int index = 0; index < count; ++index) {
            const auto size_line = co_await line(current);
            const auto size = static_cast<std::size_t>(std::stoul(std::string(std::string_view(size_line).substr(1))));
            if (current.buffer_.size() < size + 2) {
                co_await asio::async_read(current.socket_, current.buffer_, asio::transfer_exactly(size + 2 - current.buffer_.size()), asio::use_awaitable);
            }
            std::string arg(size, '\0');
            std::istream input(&current.buffer_);
            input.read(arg.data(), static_cast<std::streamsize>(size));
            input.ignore(2);
            args.push_back(std::move(arg));
        }
        co_return args;
    }

    asio::awaitable<void> accept_loop() {
        for (;;) {
            auto current = std::make_shared<session>(io_);
            co_await acceptor_.async_accept(current->socket_, asio::use_awaitable);
            sessions_.push_back(current);
            asio::co_spawn(io_, serve(current), asio::detached);
        }
    }

    static bool matches(std::string_view pattern, std::string_view channel) {
        if (!pattern.empty() && pattern.back() == '*') {
            return channel.starts_with(pattern.substr(0, pattern.size() - 1));
        }
        return pattern == channel;
    }

    asio::awaitable<std::size_t> deliver(std::string_view channel, std::string_view payload) {
        std::size_t receivers = 0;
        // A new session may be accepted between writes; index instead of iterating.
        for (std::size_t index = 0; index < sessions_.size(); ++index) {
            const auto target = sessions_[index];
            if (!target->socket_.is_open()) {
                continue;
            }
            if (target->channels_.contains(std::string(channel))) {
                const auto frame = "*3\r\n" + bulk("message") + bulk(channel) + bulk(payload);
                co_await asio::async_write(target->socket_, asio::buffer(frame), asio::use_awaitable);
                ++receivers;
            }
            for (const auto& pattern : target->patterns_) {
                if (matches(pattern, channel)) {
                    const auto frame = "*4\r\n" + bulk("pmessage") + bulk(pattern) + bulk(channel) + bulk(payload);
                    co_await asio::async_write(target->socket_, asio::buffer(frame), asio::use_awaitable);
                    ++receivers;
                }
            }
        }
        co_return receivers;
    }

    asio::awaitable<void> serve(std::shared_ptr<session> current) {
        try {
            for (;;) {
                const auto args = co_await command(*current);
                std::string reply{};
                bool close_after_reply = false;
                if (args.front() == "SELECT" || args.front() == "AUTH") {
                    reply = "+OK\r\n";
                } else if (args.front() == "PUBLISH") {
                    const auto receivers = co_await deliver(args.at(1), args.at(2));
                    reply = ":" + std::string(std::to_string(receivers)) + "\r\n";
                } else if (args.front() == "SUBSCRIBE" || args.front() == "PSUBSCRIBE") {
                    const bool pattern = args.front() == "PSUBSCRIBE";
                    for (std::size_t index = 1; index < args.size(); ++index) {
                        const auto& name = args[index];
                        // A command whose reply never comes.
                        if (name == "unanswered") {
                            continue;
                        }
                        if (name == "denied") {
                            reply += "-NOPERM no permissions to access this channel\r\n";
                            continue;
                        }
                        if (name == "malformed") {
                            reply += "*2\r\n" + bulk("subscribe") + bulk(name);
                            continue;
                        }
                        (pattern ? current->patterns_ : current->channels_).insert(name);
                        reply += push(pattern ? "psubscribe" : "subscribe", name, current->channels_.size() + current->patterns_.size());
                        if (name == "close") {
                            close_after_reply = true;
                        }
                    }
                } else if (args.front() == "UNSUBSCRIBE" || args.front() == "PUNSUBSCRIBE") {
                    const bool pattern = args.front() == "PUNSUBSCRIBE";
                    auto& names = pattern ? current->patterns_ : current->channels_;
                    const auto kind = pattern ? "punsubscribe" : "unsubscribe";
                    if (args.size() == 1 && names.empty()) {
                        reply = "*3\r\n" + bulk(kind) + "$-1\r\n:" + std::string(std::to_string(current->channels_.size() + current->patterns_.size())) + "\r\n";
                    } else if (args.size() == 1) {
                        while (!names.empty()) {
                            const auto name = *names.begin();
                            names.erase(names.begin());
                            reply += push(kind, name, current->channels_.size() + current->patterns_.size());
                        }
                    } else {
                        for (std::size_t index = 1; index < args.size(); ++index) {
                            names.erase(args[index]);
                            reply += push(kind, args[index], current->channels_.size() + current->patterns_.size());
                        }
                    }
                } else if (args.front() == "PING") {
                    ++pings_;
                    if (ping_ == ping_policy::ignore) {
                        continue;
                    }
                    reply = current->channels_.empty() && current->patterns_.empty() ? std::string("+PONG\r\n") : "*2\r\n" + bulk("pong") + bulk("");
                } else {
                    reply = "-ERR unknown command\r\n";
                }
                co_await asio::async_write(current->socket_, asio::buffer(reply), asio::use_awaitable);
                if ((args.front() == "UNSUBSCRIBE" || args.front() == "PUNSUBSCRIBE") &&
                    unsubscribe_read_gate_.expiry() == asio::steady_timer::time_point::max()) {
                    std::error_code gate_error;
                    co_await unsubscribe_read_gate_.async_wait(asio::redirect_error(asio::use_awaitable, gate_error));
                }
                if (close_after_reply) {
                    std::error_code ignored;
                    current->socket_.close(ignored);
                    co_return;
                }
            }
        } catch (const std::system_error&) {
            std::error_code ignored;
            current->socket_.close(ignored);
        }
    }

    const ping_policy ping_;
    std::atomic<std::size_t> pings_{0};
    asio::io_context io_;
    asio::steady_timer unsubscribe_read_gate_{io_};
    asio::ip::tcp::acceptor acceptor_;
    std::uint16_t port_;
    std::vector<std::shared_ptr<session>> sessions_{};
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::future<void> done_;
    std::thread thread_;
};

ruvia::task<void> check_events_arrive_in_wire_order(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    auto subscription = redis.subscription();

    bool rejected_early_read = false;
    try {
        (void)co_await subscription.read();
    } catch (const std::logic_error&) {
        rejected_early_read = true;
    }
    EXPECT_TRUE(rejected_early_read);

    co_await subscription.subscribe("news", std::string_view("bin\0ary", 7));
    co_await subscription.psubscribe("news*");

    auto first = co_await subscription.read();
    EXPECT_TRUE(first && first->confirmation() && !first->message());
    EXPECT_TRUE(first && first->confirmation() && first->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::subscribed);
    EXPECT_TRUE(first && first->confirmation() && first->confirmation()->name() == "news" && first->confirmation()->subscription_count() == 1);
    auto second = co_await subscription.read();
    EXPECT_TRUE(second && second->confirmation() && second->confirmation()->name() == std::string_view("bin\0ary", 7) && second->confirmation()->subscription_count() == 2);
    auto third = co_await subscription.read();
    EXPECT_TRUE(third && third->confirmation() && third->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::pattern_subscribed);
    EXPECT_TRUE(third && third->confirmation() && third->confirmation()->name() == "news*" && third->confirmation()->subscription_count() == 3);

    // The ordinary pool publishes; the dedicated connection receives both the
    // direct and the pattern delivery, in that order.
    const auto receivers = co_await redis.publish("news", std::string_view("pay\0load", 8));
    EXPECT_TRUE(receivers == 2);
    auto message = co_await subscription.read();
    EXPECT_TRUE(message && message->message() && !message->confirmation());
    EXPECT_TRUE(message && message->message() && message->message()->channel() == "news" && !message->message()->pattern());
    EXPECT_TRUE(message && message->message() && message->message()->payload() == std::string_view("pay\0load", 8));
    // The event borrows the current reply until the next read starts.
    const std::string retained(message->message()->payload());
    auto pattern_message = co_await subscription.read();
    EXPECT_TRUE(pattern_message && pattern_message->message());
    EXPECT_TRUE(pattern_message && pattern_message->message() && pattern_message->message()->pattern() == "news*" && pattern_message->message()->channel() == "news");
    EXPECT_TRUE(pattern_message && pattern_message->message() && pattern_message->message()->payload() == retained);

    auto pipeline = redis.pipeline();
    pipeline.publish("nobody", "x").publish("newsroom", "y");
    const auto counts = co_await std::move(pipeline).exec();
    EXPECT_TRUE(counts.size() == 2 && counts[0].integer() == 0 && counts[1].integer() == 1);
    auto room = co_await subscription.read();
    EXPECT_TRUE(room && room->message() && room->message()->pattern() == "news*" && room->message()->channel() == "newsroom" && room->message()->payload() == "y");

    co_await subscription.unsubscribe("news");
    auto left = co_await subscription.read();
    EXPECT_TRUE(left && left->confirmation() && left->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::unsubscribed);
    EXPECT_TRUE(left && left->confirmation() && left->confirmation()->name() == "news" && left->confirmation()->subscription_count() == 2);
    co_await subscription.punsubscribe();
    auto left_pattern = co_await subscription.read();
    EXPECT_TRUE(left_pattern && left_pattern->confirmation() && left_pattern->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::pattern_unsubscribed);
    EXPECT_TRUE(left_pattern && left_pattern->confirmation() && left_pattern->confirmation()->name() == "news*" && left_pattern->confirmation()->subscription_count() == 1);
    co_await subscription.punsubscribe();
    auto nothing_left = co_await subscription.read();
    EXPECT_TRUE(nothing_left && nothing_left->confirmation() && nothing_left->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::pattern_unsubscribed);
    EXPECT_TRUE(nothing_left && nothing_left->confirmation() && !nothing_left->confirmation()->name());
    EXPECT_TRUE(nothing_left && nothing_left->confirmation() && nothing_left->confirmation()->subscription_count() == 1);

    bool rejected_empty = false;
    try {
        (void)subscription.subscribe({});
    } catch (const std::invalid_argument&) {
        rejected_empty = true;
    }
    EXPECT_TRUE(rejected_empty);

    co_await client.shutdown();
}

ruvia::task<void> check_empty_names_keep_their_wire_identity(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    auto subscription = redis.subscription();
    co_await subscription.subscribe("");
    co_await subscription.psubscribe("");
    auto event = co_await subscription.read();
    EXPECT_TRUE(event && event->confirmation() && !event->message());
    if (event && event->confirmation()) {
        EXPECT_EQ(event->confirmation()->kind(), ruvia::redis_pubsub_confirmation_kind::subscribed);
        EXPECT_TRUE(event->confirmation()->name().has_value());
        EXPECT_TRUE(event->confirmation()->name() == "");
        EXPECT_EQ(event->confirmation()->subscription_count(), 1);
    }
    event = co_await subscription.read();
    if (event && event->confirmation()) {
        EXPECT_EQ(event->confirmation()->kind(), ruvia::redis_pubsub_confirmation_kind::pattern_subscribed);
        EXPECT_TRUE(event->confirmation()->name() == "");
        EXPECT_EQ(event->confirmation()->subscription_count(), 2);
    } else {
        EXPECT_TRUE(false);
    }
    const auto payload = std::string_view("a\0b", 3);
    EXPECT_EQ(co_await redis.publish("", payload), 2);
    for (const bool pattern : {false, true}) {
        event = co_await subscription.read();
        EXPECT_TRUE(event && event->message() && !event->confirmation());
        if (event && event->message()) {
            EXPECT_EQ(event->message()->channel(), "");
            EXPECT_EQ(event->message()->payload(), payload);
            EXPECT_EQ(event->message()->pattern().has_value(), pattern);
            if (pattern) {
                EXPECT_TRUE(event->message()->pattern() == "");
            }
        }
    }
    for (const bool pattern : {false, true}) {
        for (const bool remove_empty_name : {true, false}) {
            if (pattern) {
                if (remove_empty_name) {
                    co_await subscription.punsubscribe("");
                } else {
                    co_await subscription.punsubscribe();
                }
            } else if (remove_empty_name) {
                co_await subscription.unsubscribe("");
            } else {
                co_await subscription.unsubscribe();
            }
            event = co_await subscription.read();
            EXPECT_TRUE(event && event->confirmation());
            if (event && event->confirmation()) {
                EXPECT_EQ(event->confirmation()->kind(), pattern ? ruvia::redis_pubsub_confirmation_kind::pattern_unsubscribed : ruvia::redis_pubsub_confirmation_kind::unsubscribed);
                EXPECT_EQ(event->confirmation()->name().has_value(), remove_empty_name);
                if (remove_empty_name) {
                    EXPECT_TRUE(event->confirmation()->name() == "");
                }
                EXPECT_EQ(event->confirmation()->subscription_count(), pattern ? 0 : 1);
            }
        }
    }
    co_await client.shutdown();
}

ruvia::task<void> check_error_reply_keeps_connection(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    auto subscription = redis.subscription();
    const std::string allowed_name(64 * 1024, 'a');
    const std::array<std::string_view, 2> channels{"denied", allowed_name};
    co_await subscription.subscribe(channels);
    bool denied = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        denied = error.code() == ruvia::backend_error_code::command_failed;
    }
    EXPECT_TRUE(denied);
    auto allowed = co_await subscription.read();
    EXPECT_TRUE(allowed && allowed->confirmation() && allowed->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::subscribed && allowed->confirmation()->name() == allowed_name);
    EXPECT_TRUE(co_await redis.publish(allowed_name, "still open") == 1);
    auto message = co_await subscription.read();
    EXPECT_TRUE(message && message->message() && message->message()->payload() == "still open");
    co_await client.shutdown();
}

ruvia::task<void> check_server_close_is_an_io_error(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"close"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "close");
    bool io_error = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        io_error = error.code() == ruvia::backend_error_code::io_error;
    }
    EXPECT_TRUE(io_error);
    // Closed is terminal: the stream ends and commands report it.
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    bool closed = false;
    try {
        co_await subscription.subscribe(channels);
    } catch (const ruvia::redis_error& error) {
        closed = error.code() == ruvia::backend_error_code::closing;
    }
    EXPECT_TRUE(closed);
    co_await client.shutdown();
}

ruvia::task<void> check_malformed_push_closes(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"malformed"};
    co_await subscription.subscribe(channels);
    bool protocol_error = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        protocol_error = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(protocol_error);
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

ruvia::task<void> check_read_timeout(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = std::chrono::milliseconds(200)}).subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    bool timed_out = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    EXPECT_TRUE(timed_out);
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

ruvia::task<void> check_expired_read_rejects_buffered_confirmation(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = std::chrono::seconds(2)}).subscription();
    // The peer writes both confirmations in one response to this command.
    co_await subscription.subscribe("first", "second");
    const auto first = co_await subscription.read();
    EXPECT_TRUE(first && first->confirmation() && first->confirmation()->name() == "first");

    bool timed_out = false;
    try {
        const auto deadline = std::chrono::steady_clock::now();
        (void)co_await subscription.read({.timeout_ = ruvia::operation_timeout(deadline)});
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    EXPECT_TRUE(timed_out);
    EXPECT_FALSE((co_await subscription.read()).has_value());
    co_await client.shutdown();
}

// A read's own operation: an already-stopped token leaves the subscription
// open, while a timeout or stop request of a waiting read closes it and fails
// that read rather than ending the stream.
ruvia::task<void> check_read_operation_options(ruvia::redis_client& client, bool cancel) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    const auto failure_of = [](ruvia::task<std::optional<ruvia::redis_pubsub_event>> read) -> ruvia::task<std::optional<std::error_code>> {
        try {
            (void)co_await std::move(read);
        } catch (const ruvia::redis_error& error) {
            co_return error.code();
        }
        co_return std::nullopt;
    };
    ruvia::stop_source stopped;
    stopped.request_stop();
    EXPECT_TRUE(co_await failure_of(subscription.read({.stop_token_ = stopped.token()})) == ruvia::backend_error_code::cancelled);
    EXPECT_THROW((void)subscription.read({.timeout_ = std::chrono::milliseconds(0)}), std::invalid_argument);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    ruvia::stop_source stop;
    ruvia::task_scope stopper(client.worker());
    const auto stop_later = [&]() -> ruvia::task<void> {
        (void)co_await ruvia::sleep_for(client.worker(), std::chrono::milliseconds(30));
        stop.request_stop();
    };
    ruvia::operation_options operation{.timeout_ = std::chrono::milliseconds(30)};
    if (cancel) {
        operation = {.stop_token_ = stop.token()};
        stopper.spawn(stop_later());
    }
    const auto code = co_await failure_of(subscription.read(std::move(operation)));
    co_await stopper.join();
    EXPECT_TRUE(code == (cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout));
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

ruvia::task<void> check_stop_token_ends_the_stream(ruvia::redis_client& client, ruvia::stop_source& stop, std::promise<void>& confirmed_promise) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.stop_token_ = stop.token()}).subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    // The test thread requests the stop while this read is pending.
    confirmed_promise.set_value();
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    bool cancelled = false;
    try {
        co_await subscription.subscribe(channels);
    } catch (const ruvia::redis_error& error) {
        cancelled = error.code() == ruvia::backend_error_code::cancelled;
    }
    EXPECT_TRUE(cancelled);
    co_await client.shutdown();
}

ruvia::task<void> check_abort_and_concurrent_reads(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");

    bool pending_ended = false;
    bool second_rejected = false;
    ruvia::task_scope scope(client.worker());
    scope.spawn([](ruvia::redis_subscription& target, bool& ended) -> ruvia::task<void> {
        ended = !(co_await target.read()).has_value();
    }(subscription, pending_ended));
    scope.spawn([](ruvia::redis_subscription& target, bool& rejected) -> ruvia::task<void> {
        try {
            (void)co_await target.read();
        } catch (const std::logic_error&) {
            rejected = true;
        }
        target.abort();
    }(subscription, second_rejected));
    co_await scope.join();
    EXPECT_TRUE(second_rejected);
    EXPECT_TRUE(pending_ended);
    co_await client.shutdown();
}

ruvia::task<void> check_client_request_stop_ends_pending_read(ruvia::redis_client& client, std::promise<void>& confirmed_promise) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    // The test thread requests client stop while this read is pending.
    confirmed_promise.set_value();
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

constexpr auto idle_probe_interval = std::chrono::milliseconds(100);
// Bounds every probe test so a probe that never fires fails instead of hanging.
constexpr auto probe_test_timeout = std::chrono::seconds(5);

[[nodiscard]] ruvia::redis_config probed_config(const pubsub_peer& peer) {
    auto config = peer.config();
    config.subscription_ping_interval_ = idle_probe_interval;
    return config;
}

ruvia::task<void> check_silent_peer_fails_the_idle_probe(ruvia::redis_client& client, const pubsub_peer& peer) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = probe_test_timeout}).subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    const auto started = std::chrono::steady_clock::now();
    bool timed_out = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_TRUE(timed_out);
    // One interval before the PING and one more for its reply; the operation
    // timeout would only end the read much later.
    EXPECT_TRUE(elapsed >= 2 * idle_probe_interval);
    EXPECT_TRUE(elapsed < probe_test_timeout / 2);
    EXPECT_TRUE(peer.pings() == 1);
    // Closed is terminal.
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

ruvia::task<void> read_late_message(ruvia::redis_subscription& subscription, std::optional<std::string>& payload) {
    auto event = co_await subscription.read();
    EXPECT_TRUE(event && event->message() && !event->confirmation());
    if (event && event->message()) {
        payload.emplace(event->message()->payload());
    }
}

ruvia::task<void> publish_after_idle_intervals(ruvia::redis_executor redis, const ruvia::worker_ref& worker) {
    (void)co_await ruvia::sleep_for(worker, 5 * idle_probe_interval);
    EXPECT_TRUE(co_await redis.publish("quiet", "late") == 1);
}

ruvia::task<void> check_answered_probes_keep_an_idle_subscription(ruvia::redis_client& client, const pubsub_peer& peer) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = probe_test_timeout}).subscription();
    co_await subscription.subscribe("quiet");
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "quiet");
    std::optional<std::string> payload;
    ruvia::task_scope scope(client.worker());
    scope.spawn(read_late_message(subscription, payload));
    scope.spawn(publish_after_idle_intervals(client.executor(), client.worker()));
    co_await scope.join();
    // The read outlived several intervals and returned the message itself:
    // every PING reply was consumed internally.
    EXPECT_TRUE(payload == "late");
    EXPECT_TRUE(peer.pings() >= 2);
    co_await client.shutdown();
}

ruvia::task<void> check_unsubscribed_connection_consumes_plain_pong(ruvia::redis_client& client, const pubsub_peer& peer) {
    co_await client.connect();
    const auto read_timeout = 4 * idle_probe_interval;
    auto subscription = client.executor().with_options({.timeout_ = read_timeout}).subscription();
    co_await subscription.subscribe("quiet");
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "quiet");
    co_await subscription.unsubscribe();
    auto left = co_await subscription.read();
    EXPECT_TRUE(left && left->confirmation() && left->confirmation()->subscription_count() == 0);
    // Without subscriptions the connection is back in normal mode and the
    // peer answers +PONG; consuming it leaves only the operation timeout.
    const auto started = std::chrono::steady_clock::now();
    bool timed_out = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    EXPECT_TRUE(timed_out);
    EXPECT_TRUE(std::chrono::steady_clock::now() - started >= read_timeout);
    EXPECT_TRUE(peer.pings() >= 2);
    co_await client.shutdown();
}

ruvia::task<void> check_unanswered_command_stands_in_for_the_ping(ruvia::redis_client& client, const pubsub_peer& peer) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = probe_test_timeout}).subscription();
    const std::array<std::string_view, 1> channels{"unanswered"};
    co_await subscription.subscribe(channels);
    const auto started = std::chrono::steady_clock::now();
    bool timed_out = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_TRUE(timed_out);
    EXPECT_TRUE(elapsed >= 2 * idle_probe_interval);
    EXPECT_TRUE(elapsed < probe_test_timeout / 2);
    // The SUBSCRIBE still owed its reply, so no PING was sent.
    EXPECT_TRUE(peer.pings() == 0);
    co_await client.shutdown();
}

ruvia::task<void> expect_subscription_confirmation(ruvia::redis_subscription& subscription, ruvia::redis_pubsub_confirmation_kind kind, std::optional<std::string_view> name, std::int64_t count) {
    const auto event = co_await subscription.read();
    const auto* confirmation = event ? event->confirmation() : nullptr;
    EXPECT_NE(confirmation, nullptr);
    if (confirmation != nullptr) {
        EXPECT_EQ(confirmation->kind(), kind);
        EXPECT_EQ(confirmation->name(), name);
        EXPECT_EQ(confirmation->subscription_count(), count);
    }
}

ruvia::task<void> expect_subscription_message(ruvia::redis_subscription& subscription, std::string_view channel, std::optional<std::string_view> pattern, std::string_view payload) {
    const auto event = co_await subscription.read();
    const auto* message = event ? event->message() : nullptr;
    EXPECT_NE(message, nullptr);
    if (message != nullptr) {
        EXPECT_EQ(message->channel(), channel);
        EXPECT_EQ(message->pattern(), pattern);
        EXPECT_EQ(message->payload(), payload);
    }
}

TEST(Ruvia, redis_subscription_read_requires_a_completed_subscribe_write) {
    using namespace std::chrono_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    for (const bool pattern : {false, true}) {
        SCOPED_TRACE(pattern ? "pattern" : "channel");
        pubsub_peer peer;
        peer.hold_reads_after_unsubscribe();
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto worker = ruvia::event_loop_attachment(io);
        auto config = peer.config();
        config.command_timeout_ = 5s;
        ruvia::redis_client client(worker.loop(), config);
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            auto subscription = connected.executor().with_options({.timeout_ = 5s}).subscription();
            if (pattern) {
                co_await subscription.punsubscribe();
            } else {
                co_await subscription.unsubscribe();
            }

            // A stopped token bounds erroneous reads without consuming a
            // pending confirmation. Read eligibility precedes cancellation.
            ruvia::stop_source stopped;
            stopped.request_stop();
            const auto expect_early_read_rejected = [&]() -> ruvia::task<void> {
                try {
                    (void)co_await subscription.read({.stop_token_ = stopped.token()});
                    ADD_FAILURE() << "read was allowed before the initial subscribe write completed";
                } catch (const std::logic_error&) {
                } catch (const ruvia::redis_error& error) {
                    ADD_FAILURE() << "expected an early-read logic error, got " << error.what();
                }
            };
            co_await expect_early_read_rejected();

            // The peer isn't reading the socket yet. Saturate the send buffer
            // so the write is suspended when spawn() returns on this worker.
            const std::string name(8 * 1024 * 1024, 'x');
            bool written = false;
            ruvia::task_scope writer(connected.worker());
            writer.spawn([](ruvia::task<void> write, bool& finished) -> ruvia::task<void> {
                co_await std::move(write);
                finished = true;
            }(pattern ? subscription.psubscribe(name) : subscription.subscribe(name), written));
            EXPECT_FALSE(written);
            co_await expect_early_read_rejected();
            peer.release_reads_after_unsubscribe();
            co_await writer.join();

            co_await expect_subscription_confirmation(subscription, pattern ? pattern_unsubscribed : unsubscribed, std::nullopt, 0);
            co_await expect_subscription_confirmation(subscription, pattern ? pattern_subscribed : subscribed, name, 1);
        });
    }
}

TEST(Ruvia, redis_subscription_delivers_confirmations_and_messages_in_wire_order) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_events_arrive_in_wire_order(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_error_reply_leaves_the_connection_open) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_error_reply_keeps_connection(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_reports_server_close_and_stays_closed) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_server_close_is_an_io_error(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_closes_on_a_malformed_push) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_malformed_push_closes(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_read_honors_the_operation_timeout) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_read_timeout(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_expired_read_rejects_a_buffered_confirmation) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_expired_read_rejects_buffered_confirmation(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_read_takes_its_own_operation_options) {
    for (const bool cancel : {false, true}) {
        SCOPED_TRACE(cancel ? "cancelled" : "timed out");
        pubsub_peer peer;
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), peer.config());
        pool.start();
        pool.loop(0).submit(check_read_operation_options(client, cancel)).take_value().take_value();
        pool.request_stop();
        pool.join();
    }
}

TEST(Ruvia, redis_subscription_stop_token_ends_the_stream) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    ruvia::stop_source stop;
    pool.start();
    std::promise<void> confirmed;
    auto operation = pool.loop(0).submit(check_stop_token_ends_the_stream(client, stop, confirmed)).take_value();
    confirmed.get_future().get();
    stop.request_stop();
    std::move(operation).take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_abort_ends_a_pending_read_and_rejects_a_second) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_abort_and_concurrent_reads(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_client_request_stop_ends_a_pending_read) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    std::promise<void> confirmed;
    auto operation = pool.loop(0).submit(check_client_request_stop_ends_pending_read(client, confirmed)).take_value();
    confirmed.get_future().get();
    client.request_stop();
    std::move(operation).take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_distinguishes_empty_channel_empty_pattern_and_nil) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_empty_names_keep_their_wire_identity(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_typed_events_against_live_redis) {
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    redis_client_test::with_live_redis_commands([](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto redis = client.executor().with_options({.timeout_ = 2s});
        auto subscription = redis.subscription();
        // The shared suffix keeps both patterns from matching other processes' channels.
        const auto channel = ruvia::test::isolated_name("ruvia:pubsub:news:\0direct"sv);
        const auto news = ruvia::test::isolated_name("ruvia:pubsub:news:*"sv);
        const auto notes = ruvia::test::isolated_name("ruvia:pubsub:[mn]otes:?"sv);
        const auto notes_channel = ruvia::test::isolated_name("ruvia:pubsub:notes:a"sv);
        constexpr auto binary = "pay\0load\r\n\xff"sv;

        co_await subscription.subscribe(channel, channel, "");
        co_await subscription.psubscribe(news, notes);
        co_await expect_subscription_confirmation(subscription, subscribed, channel, 1);
        co_await expect_subscription_confirmation(subscription, subscribed, channel, 1);
        co_await expect_subscription_confirmation(subscription, subscribed, ""sv, 2);
        co_await expect_subscription_confirmation(subscription, pattern_subscribed, news, 3);
        co_await expect_subscription_confirmation(subscription, pattern_subscribed, notes, 4);

        EXPECT_EQ(co_await redis.publish(channel, binary), 2);
        co_await expect_subscription_message(subscription, channel, std::nullopt, binary);
        co_await expect_subscription_message(subscription, channel, news, binary);
        EXPECT_EQ(co_await redis.publish("", ""), 1);
        co_await expect_subscription_message(subscription, "", std::nullopt, "");

        co_await subscription.unsubscribe(channel, "");
        co_await expect_subscription_confirmation(subscription, unsubscribed, channel, 3);
        co_await expect_subscription_confirmation(subscription, unsubscribed, ""sv, 2);
        co_await subscription.unsubscribe();
        co_await expect_subscription_confirmation(subscription, unsubscribed, std::nullopt, 2);
        EXPECT_EQ(co_await redis.publish(channel, binary), 1);
        co_await expect_subscription_message(subscription, channel, news, binary);

        co_await subscription.punsubscribe(news);
        co_await expect_subscription_confirmation(subscription, pattern_unsubscribed, news, 1);
        EXPECT_EQ(co_await redis.publish(channel, binary), 0);
        EXPECT_EQ(co_await redis.publish(notes_channel, binary), 1);
        co_await expect_subscription_message(subscription, notes_channel, notes, binary);
        co_await subscription.punsubscribe();
        co_await expect_subscription_confirmation(subscription, pattern_unsubscribed, notes, 0);
        co_await subscription.punsubscribe();
        co_await expect_subscription_confirmation(subscription, pattern_unsubscribed, std::nullopt, 0);

        co_await subscription.subscribe(channel);
        co_await expect_subscription_confirmation(subscription, subscribed, channel, 1);
        EXPECT_EQ(co_await redis.publish(channel, binary), 1);
        co_await expect_subscription_message(subscription, channel, std::nullopt, binary);
    });
}

TEST(Ruvia, redis_subscription_cancellation_and_reuse_against_live_redis) {
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    redis_client_test::with_live_redis_commands([](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto redis = client.executor().with_options({.timeout_ = 2s});
        auto subscription = redis.subscription();
        const auto channel = ruvia::test::isolated_name("ruvia:pubsub:cancellation"sv);
        co_await subscription.subscribe(channel);
        const auto expect_cancelled_read = [&](ruvia::stop_token token) -> ruvia::task<void> {
            std::optional<std::error_code> code;
            try {
                (void)co_await subscription.read({.stop_token_ = std::move(token)});
            } catch (const ruvia::redis_error& error) {
                code = error.code();
            }
            EXPECT_EQ(code, ruvia::backend_error_code::cancelled);
        };

        ruvia::stop_source already_stopped;
        already_stopped.request_stop();
        co_await expect_cancelled_read(already_stopped.token());
        co_await expect_subscription_confirmation(subscription, ruvia::redis_pubsub_confirmation_kind::subscribed, channel, 1);

        ruvia::stop_source in_flight;
        ruvia::task_scope waiting(client.worker());
        waiting.spawn(expect_cancelled_read(in_flight.token()));
        in_flight.request_stop();
        co_await waiting.join();
        EXPECT_FALSE((co_await subscription.read()).has_value());

        // Redis may observe the closed socket after the publisher's next command.
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        auto receivers = co_await redis.publish(channel, "retired");
        while (receivers != 0 && std::chrono::steady_clock::now() < deadline) {
            (void)co_await ruvia::sleep_for(client.worker(), 5ms);
            receivers = co_await redis.publish(channel, "retired");
        }
        EXPECT_EQ(receivers, 0);

        auto replacement = redis.subscription();
        co_await replacement.subscribe(channel);
        co_await expect_subscription_confirmation(replacement, ruvia::redis_pubsub_confirmation_kind::subscribed, channel, 1);
        EXPECT_EQ(co_await redis.publish(channel, "fresh"), 1);
        co_await expect_subscription_message(replacement, channel, std::nullopt, "fresh");
    });
}

TEST(Ruvia, redis_subscription_idle_probe_fails_a_silent_peer) {
    pubsub_peer peer(ping_policy::ignore);
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_silent_peer_fails_the_idle_probe(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_answered_probes_keep_an_idle_subscription) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_answered_probes_keep_an_idle_subscription(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_idle_probe_accepts_the_unsubscribed_pong) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_unsubscribed_connection_consumes_plain_pong(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_idle_probe_relies_on_an_unanswered_command) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_unanswered_command_stands_in_for_the_ping(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_owned_results_outlive_client_retirement_and_destruction) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    const std::string expected(256, 'v');
    redis_client_test::scripted_redis_peer peer({redis_client_test::redis_bulk_reply(expected)});
    std::optional<ruvia::redis_value> retained;
    {
        ruvia::redis_client client(worker.loop(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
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
    } catch (const std::system_error&) {
        failed = true;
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

ruvia::task<void> check_subscription_retained_past_shutdown(std::optional<ruvia::redis_client>& client) {
    co_await client->connect();
    auto retained = client->executor().subscription();
    co_await retained.subscribe("events");
    const auto confirmed = co_await retained.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation());
    co_await client->shutdown();
    client.reset();
    retained.abort();
    bool read_rejected = false;
    try {
        (void)co_await retained.read();
    } catch (const std::logic_error&) {
        read_rejected = true;
    }
    bool subscribe_rejected = false;
    try {
        (void)retained.subscribe("other");
    } catch (const std::logic_error&) {
        subscribe_rejected = true;
    }
    EXPECT_TRUE(read_rejected);
    EXPECT_TRUE(subscribe_rejected);
}

TEST(Ruvia, redis_subscription_retained_past_client_shutdown_expires_cleanly) {
    pubsub_peer peer;
    ruvia::event_loop_pool pool({.loop_count_ = 1});
    std::optional<ruvia::redis_client> client;
    client.emplace(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_subscription_retained_past_shutdown(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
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
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            if (active_socket_ != nullptr) {
                active_socket_->close(ignored);
            }
        });
        if (thread_.joinable()) {
            thread_.join();
        }
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

private:
    static asio::awaitable<std::size_t> read_command_count(asio::ip::tcp::socket& socket, std::string& input, std::array<char, 1024>& buffer) {
        const auto try_consume = [&]() -> std::optional<std::size_t> {
            std::size_t pos = 0;
            if (input.empty() || input[pos] != '*') {
                return std::nullopt;
            }
            const auto header_end = input.find("\r\n", pos);
            if (header_end == std::string::npos) {
                return std::nullopt;
            }
            const auto count = std::stoul(std::string(std::string_view(input).substr(pos + 1, header_end - pos - 1)));
            pos = header_end + 2;
            for (std::size_t i = 0; i < count; ++i) {
                if (pos >= input.size() || input[pos] != '$') {
                    return std::nullopt;
                }
                const auto len_end = input.find("\r\n", pos);
                if (len_end == std::string::npos) {
                    return std::nullopt;
                }
                const auto len = std::stoul(std::string(std::string_view(input).substr(pos + 1, len_end - pos - 1)));
                pos = len_end + 2;
                if (input.size() < pos + len + 2) {
                    return std::nullopt;
                }
                pos += len + 2;
            }
            input.erase(0, pos);
            return count;
        };
        for (;;) {
            if (const auto count = try_consume()) {
                co_return *count;
            }
            const auto bytes = co_await socket.async_read_some(asio::buffer(buffer), asio::use_awaitable);
            input.append(buffer.data(), bytes);
        }
    }

    asio::awaitable<void> serve_connection(std::size_t& step) {
        using namespace std::chrono_literals;
        asio::ip::tcp::socket socket(io_);
        co_await acceptor_.async_accept(socket, asio::use_awaitable);
        active_socket_ = &socket;
        struct socket_guard final {
            asio::ip::tcp::socket*& slot_;
            ~socket_guard() {
                slot_ = nullptr;
            }
        } guard{active_socket_};
        std::string input;
        std::array<char, 1024> buffer{};
        asio::steady_timer timer(io_);
        const auto wait_for = [&](std::chrono::milliseconds delay) -> asio::awaitable<void> {
            timer.expires_after(delay);
            co_await timer.async_wait(asio::use_awaitable);
        };
        for (;;) {
            (void)co_await read_command_count(socket, input, buffer);
            ++step;
            if (step == 1) {
                co_await asio::async_write(socket, asio::buffer("+OK\r\n", 5), asio::use_awaitable);
            } else if (step == 2) {
                co_await wait_for(200ms);
                co_await asio::async_write(socket, asio::buffer("$4\r\nhold\r\n", 10), asio::use_awaitable);
            } else if (step == 3) {
                co_await wait_for(180ms);
                co_await asio::async_write(socket, asio::buffer("$6\r\nparked\r\n", 12), asio::use_awaitable);
                std::error_code ignored;
                socket.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
                socket.close(ignored);
                co_return;
            } else if (step == 4) {
                co_await wait_for(180ms);
                co_await asio::async_write(socket, asio::buffer("+OK\r\n", 5), asio::use_awaitable);
            } else {
                co_await wait_for(180ms);
                co_await asio::async_write(socket, asio::buffer("$11\r\nreconnected\r\n", 18), asio::use_awaitable);
                co_return;
            }
        }
    }

    asio::awaitable<void> serve() {
        try {
            std::size_t step = 0;
            co_await serve_connection(step);
            co_await serve_connection(step);
        } catch (...) {
        }
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ip::tcp::socket* active_socket_{nullptr};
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
    ruvia::task_scope tasks(client.worker());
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
    ruvia::event_loop_pool pool({.loop_count_ = 1});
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

}  // namespace redis_subscription_tests

namespace {

template <typename value_type>
concept redis_value_allows_rvalue_string = requires(value_type v) { std::move(v).string(); };
template <typename value_type>
concept redis_value_allows_rvalue_error = requires(value_type v) { std::move(v).error(); };
template <typename value_type>
concept redis_value_allows_rvalue_array = requires(value_type v) { std::move(v).array(); };
template <typename value_type>
concept redis_value_allows_take_string = requires(value_type v) { std::move(v).take_string(); };
template <typename value_type>
concept redis_value_allows_take_error = requires(value_type v) { std::move(v).take_error(); };
template <typename value_type>
concept redis_value_allows_take_array = requires(value_type v) { std::move(v).take_array(); };
template <typename result_type>
concept redis_set_result_allows_take_previous = requires(result_type r) { std::move(r).take_previous(); };
template <typename kv_type>
concept redis_kv_allows_take = requires(kv_type kv) { std::move(kv).take_key(); std::move(kv).take_value(); };
template <typename sv_type>
concept redis_scored_allows_take_value = requires(sv_type sv) { std::move(sv).take_value(); };
template <typename page_type>
concept redis_scan_allows_take_entries = requires(page_type p) { std::move(p).take_entries(); };
template <typename entry_type>
concept redis_stream_entry_allows_take = requires(entry_type e) { std::move(e).take_id(); std::move(e).take_fields(); };
template <typename read_type>
concept redis_stream_read_allows_take = requires(read_type sr) { std::move(sr).take_stream(); std::move(sr).take_entries(); };
template <typename exec_type>
concept redis_executor_allows_blpop_init_list = requires(const exec_type& ex, ruvia::redis_block_wait w) { ex.blpop(std::initializer_list<std::string_view>{}, w); };
template <typename exec_type>
concept redis_executor_allows_brpop_init_list = requires(const exec_type& ex, ruvia::redis_block_wait w) { ex.brpop(std::initializer_list<std::string_view>{}, w); };
template <typename exec_type>
concept redis_executor_allows_xread_init_list = requires(const exec_type& ex) { ex.xread(std::initializer_list<ruvia::redis_stream_read_view>{}); };
template <typename exec_type>
concept redis_executor_allows_xread_group_init_list = requires(const exec_type& ex) { ex.xread_group("g", "c", std::initializer_list<ruvia::redis_stream_read_view>{}); };

}  // namespace

TEST(Ruvia, redis_result_types_support_zero_copy_take_and_reject_initializer_lists) {
    static_assert(!redis_value_allows_rvalue_string<ruvia::redis_value>);
    static_assert(!redis_value_allows_rvalue_error<ruvia::redis_value>);
    static_assert(!redis_value_allows_rvalue_array<ruvia::redis_value>);
    static_assert(redis_value_allows_take_string<ruvia::redis_value>);
    static_assert(redis_value_allows_take_error<ruvia::redis_value>);
    static_assert(redis_value_allows_take_array<ruvia::redis_value>);
    static_assert(redis_set_result_allows_take_previous<ruvia::redis_set_result>);
    static_assert(redis_kv_allows_take<ruvia::redis_key_value>);
    static_assert(redis_scored_allows_take_value<ruvia::redis_scored_value>);
    static_assert(redis_scan_allows_take_entries<ruvia::redis_scan_result>);
    static_assert(redis_stream_entry_allows_take<ruvia::redis_stream_entry>);
    static_assert(redis_stream_read_allows_take<ruvia::redis_stream_read_result>);
    static_assert(!redis_executor_allows_blpop_init_list<ruvia::redis_executor>);
    static_assert(!redis_executor_allows_brpop_init_list<ruvia::redis_executor>);
    static_assert(!redis_executor_allows_xread_init_list<ruvia::redis_executor>);
    static_assert(!redis_executor_allows_xread_group_init_list<ruvia::redis_executor>);

    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    const std::string expected_str(256, 'v');
    const std::string expected_err(160, 'e');
    redis_client_test::scripted_redis_peer peer({
        redis_client_test::redis_bulk_reply(expected_str),
        "-" + expected_err + "\r\n",
        "*1\r\n" + redis_client_test::redis_bulk_reply(expected_str),
    });
    ruvia::redis_client client(worker.loop(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();

        auto str_reply = co_await redis.command("GET", "k");
        const char* const str_ptr = str_reply.string().data();
        const std::string taken_str = std::move(str_reply).take_string();
        EXPECT_EQ(taken_str.data(), str_ptr);
        EXPECT_TRUE(str_reply.is_null());

        auto err_reply = co_await redis.command("GET", "k");
        const char* const err_ptr = err_reply.error().data();
        const std::string taken_err = std::move(err_reply).take_error();
        EXPECT_EQ(taken_err.data(), err_ptr);
        EXPECT_TRUE(err_reply.is_null());

        auto arr_reply = co_await redis.command("MGET", "k");
        const auto* const arr_ptr = arr_reply.array().data();
        const char* const elem_ptr = arr_reply.array()[0].string().data();
        auto taken_arr = std::move(arr_reply).take_array();
        EXPECT_EQ(taken_arr.data(), arr_ptr);
        EXPECT_EQ(taken_arr.size(), std::size_t{1});
        if (taken_arr.size() == std::size_t{1}) {
            EXPECT_EQ(std::move(taken_arr[0]).take_string().data(), elem_ptr);
        }
        EXPECT_TRUE(arr_reply.is_null());
        EXPECT_THROW((void)std::move(arr_reply).take_array(), std::logic_error);
    });
    peer.join();
}

TEST(Ruvia, redis_executor_xread_and_info_encode_decode_and_route_blocking_pool) {
    using namespace std::chrono_literals;
    const auto stream_reply = [](std::string_view first_key) {
        return "*2\r\n*2\r\n" + redis_client_test::redis_bulk_reply(first_key) +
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
            std::vector<std::string> replies_;
            std::vector<std::vector<std::string>> commands_{};
            std::string input_{};
            std::array<char, 1024> buffer_{};
            std::size_t next_reply_{0};

            connection_state(asio::io_context& io, std::vector<std::string> replies) :
                socket_(io),
                replies_(std::move(replies)) {}
        };

        two_pool_redis_peer(std::vector<std::string> regular_replies, std::vector<std::string> blocking_replies) :
            acceptor_(io_, {asio::ip::tcp::v4(), 0}),
            conns_{
                std::make_shared<connection_state>(io_, std::move(regular_replies)),
                std::make_shared<connection_state>(io_, std::move(blocking_replies)),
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
            if (!stopped_.exchange(true)) {
                asio::post(io_, [this] {
                    std::error_code ec;
                    acceptor_.close(ec);
                    for (auto& conn : conns_) {
                        conn->socket_.close(ec);
                    }
                });
            }
            if (thread_.joinable()) {
                thread_.join();
            }
        }

        static bool take_command(std::string& input, std::vector<std::string>& args) {
            std::size_t pos = 0;
            const auto read_line = [&](char prefix, std::size_t& number) {
                if (pos >= input.size() || input[pos] != prefix) {
                    return false;
                }
                const auto end = input.find("\r\n", pos);
                if (end == std::string::npos) {
                    return false;
                }
                number = std::stoul(std::string(std::string_view(input).substr(pos + 1, end - pos - 1)));
                pos = end + 2;
                return true;
            };
            std::size_t count = 0;
            if (!read_line('*', count)) {
                return false;
            }
            std::vector<std::string> parsed{};
            for (std::size_t i = 0; i < count; ++i) {
                std::size_t length = 0;
                if (!read_line('$', length) || input.size() < pos + length + 2) {
                    return false;
                }
                parsed.emplace_back(input, pos, length);
                pos += length + 2;
            }
            input.erase(0, pos);
            args = std::move(parsed);
            return true;
        }

        void accept_next(std::size_t index) {
            if (index >= conns_.size()) {
                return;
            }
            auto conn = conns_[index];
            acceptor_.async_accept(conn->socket_, [this, index, conn](const std::error_code& ec) {
                if (ec) {
                    return;
                }
                read_loop(conn);
                accept_next(index + 1);
            });
        }

        void read_loop(const std::shared_ptr<connection_state>& conn) {
            conn->socket_.async_read_some(asio::buffer(conn->buffer_), [this, conn](const std::error_code& ec, std::size_t bytes) {
                if (ec) {
                    return;
                }
                conn->input_.append(conn->buffer_.data(), bytes);
                std::vector<std::string> args{};
                while (take_command(conn->input_, args)) {
                    conn->commands_.push_back(args);
                    const std::string reply(conn->next_reply_ < conn->replies_.size() ? conn->replies_[conn->next_reply_++] : std::string("-ERR unscripted\r\n"));
                    std::error_code write_ec;
                    asio::write(conn->socket_, asio::buffer(reply), write_ec);
                    if (write_ec) {
                        return;
                    }
                }
                read_loop(conn);
            });
        }

        asio::io_context io_;
        asio::ip::tcp::acceptor acceptor_;
        std::array<std::shared_ptr<connection_state>, 2> conns_;
        std::atomic<bool> stopped_{false};
        std::thread thread_;
    };

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    two_pool_redis_peer peer(
        {
            stream_reply(""),
            stream_reply(""),
            redis_client_test::redis_bulk_reply(info_all),
            redis_client_test::redis_bulk_reply(info_mem),
            redis_client_test::redis_bulk_reply(info_mem),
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
    const auto& regular_cmds = peer.conns_[0]->commands_;
    ASSERT_EQ(regular_cmds.size(), std::size_t{5});
    EXPECT_EQ(regular_cmds[0], (std::vector<std::string>{"XREAD", "COUNT", "5", "STREAMS", "", "streamB", "0-0", "1-0"}));
    EXPECT_EQ(regular_cmds[1], (std::vector<std::string>{"XREADGROUP", "GROUP", "group", "consumer", "STREAMS", "", "streamB", ">", ">"}));
    EXPECT_EQ(regular_cmds[2], (std::vector<std::string>{"INFO"}));
    EXPECT_EQ(regular_cmds[3], (std::vector<std::string>{"INFO", "memory"}));
    EXPECT_EQ(regular_cmds[4], (std::vector<std::string>{"INFO", "memory"}));

    const auto& blocking_cmds = peer.conns_[1]->commands_;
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
            if (stopped_.exchange(true)) {
                return;
            }
            asio::post(io_, [this] {
                std::error_code ec;
                acceptor_.close(ec);
                socket_.close(ec);
            });
            if (thread_.joinable()) {
                thread_.join();
            }
        }

        static bool take_command(std::string& input, std::vector<std::string>& args) {
            std::size_t pos = 0;
            const auto read_line = [&](char prefix, std::size_t& number) {
                if (pos >= input.size() || input[pos] != prefix) {
                    return false;
                }
                const auto end = input.find("\r\n", pos);
                if (end == std::string::npos) {
                    return false;
                }
                number = std::stoul(std::string(std::string_view(input).substr(pos + 1, end - pos - 1)));
                pos = end + 2;
                return true;
            };
            std::size_t count = 0;
            if (!read_line('*', count)) {
                return false;
            }
            std::vector<std::string> parsed{};
            for (std::size_t i = 0; i < count; ++i) {
                std::size_t length = 0;
                if (!read_line('$', length) || input.size() < pos + length + 2) {
                    return false;
                }
                parsed.emplace_back(input, pos, length);
                pos += length + 2;
            }
            input.erase(0, pos);
            args = std::move(parsed);
            return true;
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
            if (received_.size() < wave_size_ || replied_wave_) {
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
                wire += "$" + std::to_string(val.size()) + "\r\n" + val + "\r\n";
            }
            asio::write(socket_, asio::buffer(wire), ec);
        }

        void read_loop() {
            socket_.async_read_some(asio::buffer(buffer_), [this](const std::error_code& ec, std::size_t bytes) {
                if (ec) {
                    return;
                }
                input_.append(buffer_.data(), bytes);
                std::vector<std::string> args{};
                while (take_command(input_, args)) {
                    received_.push_back(args);
                    if (replied_wave_) {
                        const std::string follow = "$5\r\nafter\r\n";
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
        std::string input_{};
        std::vector<std::vector<std::string>> received_{};
        std::atomic<std::size_t> accepts_{0};
        bool released_{false};
        bool primed_{false};
        bool replied_wave_{false};
        std::atomic<bool> stopped_{false};
        std::thread thread_;
    };

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    batch_wave_redis_peer peer(4);
    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .pool_size_per_worker_ = 1,
                                              });
    std::array<std::optional<std::string>, 4> values{};
    std::array<std::optional<std::error_code>, 2> cancelled_codes{};
    std::optional<std::string> after_value;
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        ruvia::stop_source cancel;
        ruvia::task_scope first_scope(connected.worker());
        ruvia::task_scope live_scope(connected.worker());
        ruvia::task_scope cancel_scope(connected.worker());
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

TEST(Ruvia, redis_batch_exec_as_and_exec_each_decode_typed_replies_and_validate_before_consume) {
    using namespace std::chrono_literals;

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    redis_client_test::scripted_redis_peer peer({
        "+PONG\r\n",
        "$5\r\nalpha\r\n",
        ":42\r\n",
        "$3\r\nold\r\n",
        ":1\r\n",
        "$3\r\none\r\n",
        "$-1\r\n",
        "+OK\r\n",
        "+QUEUED\r\n",
        "+QUEUED\r\n",
        "+QUEUED\r\n",
        "+QUEUED\r\n",
        "*4\r\n$-1\r\n$0\r\n\r\n-WRONGTYPE Operation against a key holding the wrong kind of value\r\n:10\r\n",
        "$-1\r\n",
        "-WRONGTYPE raw reply\r\n",
        "+OK\r\n",
        "+QUEUED\r\n",
        "*0\r\n",
    });
    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .pool_size_per_worker_ = 1,
                                              });
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});

        auto pipe = redis.pipeline();
        pipe.ping()
            .get("k1")
            .incr("counter")
            .set("k2", "new", {.previous_value_ = ruvia::redis_set_previous_value_policy::return_})
            .command("WAIT", "1", "100");

        // Arity and type mismatches reject synchronously without consuming `pipe`.
        EXPECT_TRUE(redis_client_test::throws_invalid_argument([&] {
            (void)std::move(pipe).exec_as<void, std::optional<std::string>>();
        }));
        EXPECT_TRUE(redis_client_test::throws_invalid_argument([&] {
            (void)std::move(pipe).exec_as<void, std::int64_t, std::int64_t, ruvia::redis_set_result, ruvia::redis_value>();
        }));

        auto tuple_res = co_await std::move(pipe).exec_as<void, std::optional<std::string>, std::int64_t, ruvia::redis_set_result, ruvia::redis_value>();
        EXPECT_EQ(std::get<1>(tuple_res), std::optional<std::string>("alpha"));
        EXPECT_EQ(std::get<2>(tuple_res), std::int64_t{42});
        EXPECT_TRUE(std::get<3>(tuple_res).applied());
        EXPECT_EQ(std::get<3>(tuple_res).previous(), std::optional<std::string>("old"));
        EXPECT_EQ(std::get<4>(tuple_res).integer(), std::int64_t{1});

        auto each_pipe = redis.pipeline();
        each_pipe.get("a").get("b");
        EXPECT_TRUE(redis_client_test::throws_invalid_argument([&] {
            (void)std::move(each_pipe).exec_each<std::int64_t>();
        }));
        const auto each_res = co_await std::move(each_pipe).exec_each<std::optional<std::string>>();
        EXPECT_EQ(each_res.size(), std::size_t{2});
        if (each_res.size() == 2) {
            EXPECT_EQ(each_res[0], std::optional<std::string>("one"));
            EXPECT_FALSE(each_res[1].has_value());
        }

        auto tx = redis.multi();
        tx.get("missing").get("empty").hget("empty", "field").incr("c");
        const auto [missing, empty, error, count] = co_await std::move(tx).exec_as<std::optional<std::string>, std::optional<std::string>, ruvia::redis_value, std::int64_t>();
        EXPECT_FALSE(missing.has_value());
        EXPECT_EQ(empty, std::optional<std::string>(""));
        EXPECT_TRUE(error.is_error() && error.error().starts_with("WRONGTYPE "));
        EXPECT_EQ(count, std::int64_t{10});

        auto raw_pipe = redis.pipeline();
        raw_pipe.get("missing").incr("wrong-type");
        const auto raw = co_await std::move(raw_pipe).exec_each<ruvia::redis_value>();
        EXPECT_EQ(raw.size(), 2U);
        if (raw.size() == 2) {
            EXPECT_TRUE(raw[0].is_null());
            EXPECT_TRUE(raw[1].is_error() && raw[1].error() == "WRONGTYPE raw reply");
        }

        auto short_tx = redis.multi();
        short_tx.get("missing");
        try {
            (void)co_await std::move(short_tx).exec_each<ruvia::redis_value>();
            ADD_FAILURE() << "accepted an EXEC array shorter than the queued commands";
        } catch (const ruvia::redis_error& exec_error) {
            EXPECT_EQ(exec_error.code(), ruvia::backend_error_code::protocol_error);
        }
    });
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
    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .pool_size_per_worker_ = 1,
                                              });
    bool second_read_rejected = false;
    bool commit_rejected = false;
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        try {
            (void)co_await redis.in_watched_transaction("k", [&](ruvia::redis_watched_transaction& tx) -> ruvia::task<void> {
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

TEST(Ruvia, redis_resp3_double_overflow_to_float_rejected) {
    using namespace std::chrono_literals;

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    redis_client_test::scripted_redis_peer peer({
        "%0\r\n",
        ",1e40\r\n",
        ",-1e40\r\n",
        ",1e40\r\n",
        ",-1e40\r\n",
    });
    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .pool_size_per_worker_ = 1,
                                                  .protocol_version_ = ruvia::redis_protocol_version::resp3,
                                              });
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        const auto pos_val = co_await redis.command("ZSCORE", "s", "m1");
        EXPECT_TRUE(pos_val.is_double());
        EXPECT_DOUBLE_EQ(pos_val.as<double>().value(), 1e40);
        try {
            (void)pos_val.as<float>();
            ADD_FAILURE() << "expected out_of_range for +1e40 as float";
        } catch (const ruvia::conversion_error& error) {
            EXPECT_EQ(error.code(), ruvia::conversion_error::code_type::out_of_range);
        }

        const auto neg_val = co_await redis.command("ZSCORE", "s", "m2");
        try {
            (void)neg_val.as<float>();
            ADD_FAILURE() << "expected out_of_range for -1e40 as float";
        } catch (const ruvia::conversion_error& error) {
            EXPECT_EQ(error.code(), ruvia::conversion_error::code_type::out_of_range);
        }

        try {
            (void)co_await redis.command<float>("ZSCORE", "s", "m3");
            ADD_FAILURE() << "expected out_of_range for direct +1e40 as float";
        } catch (const ruvia::conversion_error& error) {
            EXPECT_EQ(error.code(), ruvia::conversion_error::code_type::out_of_range);
        }

        try {
            (void)co_await redis.command<std::optional<float>>("ZSCORE", "s", "m4");
            ADD_FAILURE() << "expected out_of_range for direct -1e40 as optional<float>";
        } catch (const ruvia::conversion_error& error) {
            EXPECT_EQ(error.code(), ruvia::conversion_error::code_type::out_of_range);
        }
    });
}

TEST(Ruvia, redis_direct_floating_text_reports_conversion_errors_not_protocol_errors) {
    using ruvia::conversion_error;
    using enum conversion_error::code_type;

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    redis_client_test::scripted_redis_peer peer({
        "%0\r\n",
        "+abc\r\n",
        "$4\r\n1e40\r\n",
        "=10\r\ntxt:1e-100\r\n",
        "$5\r\n1e40x\r\n",
        "*2\r\n#t\r\n,1\r\n",
        "*2\r\n_\r\n,2\r\n",
        "*5\r\n$3\r\ninf\r\n+-inf\r\n=7\r\ntxt:nan\r\n+2.5\r\n,inf\r\n",
        ",not-a-double\r\n",
    });
    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .pool_size_per_worker_ = 1,
                                                  .protocol_version_ = ruvia::redis_protocol_version::resp3,
                                              });
    ruvia::test::drive_backend_client(worker, client, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto expect_conversion = [](ruvia::task<float> reply, conversion_error::code_type expected) -> ruvia::task<void> {
            try {
                (void)co_await std::move(reply);
                ADD_FAILURE() << "expected a floating-point conversion error";
            } catch (const conversion_error& error) {
                EXPECT_EQ(error.code(), expected);
            }
        };
        co_await expect_conversion(redis.command<float>("GET", "malformed"), invalid_format);
        co_await expect_conversion(redis.command<float>("GET", "overflow"), out_of_range);
        co_await expect_conversion(redis.command<float>("GET", "underflow"), out_of_range);
        co_await expect_conversion(redis.command<float>("GET", "trailing"), invalid_format);

        try {
            (void)co_await redis.command<std::vector<double>>("LRANGE", "boolean", "0", "-1");
            ADD_FAILURE() << "expected a conversion error for a boolean in a floating-point vector";
        } catch (const conversion_error& error) {
            EXPECT_EQ(error.code(), invalid_format);
        }
        try {
            (void)co_await redis.command<std::vector<double>>("LRANGE", "nil", "0", "-1");
            ADD_FAILURE() << "expected a protocol error for nil in a non-optional vector element";
        } catch (const ruvia::redis_error& error) {
            EXPECT_EQ(error.code(), ruvia::backend_error_code::protocol_error);
        }

        const auto values = co_await redis.command<std::vector<double>>("LRANGE", "values", "0", "-1");
        if (values.size() == 5) {
            const double infinity = std::numeric_limits<double>::infinity();
            EXPECT_EQ(values[0], infinity);
            EXPECT_EQ(values[1], -infinity);
            EXPECT_TRUE(std::isnan(values[2]));
            EXPECT_EQ(values[3], 2.5);
            EXPECT_EQ(values[4], infinity);
        } else {
            ADD_FAILURE() << "expected five decoded doubles";
        }

        try {
            (void)co_await redis.command<double>("GET", "malformed-wire");
            ADD_FAILURE() << "expected a RESP protocol error";
        } catch (const ruvia::redis_error& error) {
            EXPECT_EQ(error.code(), ruvia::backend_error_code::protocol_error);
        }
    });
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
static_assert(!can_call_rvalue_watched_tx<ruvia::redis_watched_transaction>);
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
            .install(use_redis(nullptr))
            .controllers<redis_public_contract_test::contract_redis_install_controller>();
        const auto resp = app.dispatch(test_request::get("/contract-redis-install/default"));
        EXPECT_EQ(resp.status(), http_status::ok);
        EXPECT_EQ(resp.body(), "not_configured");
    }

    redis_client_test::scripted_redis_peer peer({"$10\r\nbound-pong\r\n"});
    event_loop_pool pool({.loop_count_ = 1});
    auto loop = pool.loop(0);
    redis_client client(loop, {
                                  .host_ = "127.0.0.1",
                                  .port_ = peer.port(),
                                  .tls_ = {.mode_ = client_tls_mode::disabled},
                                  .pool_size_per_worker_ = 1,
                              });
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

    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .pool_size_per_worker_ = 1,
                                              });

    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});

        // 1. void callback commit -> true
        const bool void_committed = co_await redis.in_watched_transaction("k", [](ruvia::redis_watched_transaction& tx) -> ruvia::task<void> {
            const auto cur = co_await tx.get("k");
            EXPECT_EQ(cur, std::optional<std::string>("10"));
            tx.queue().set("k", "11");
        });
        EXPECT_TRUE(void_committed);

        // 2. value callback commit -> optional<int64_t>(12)
        const auto val_committed = co_await redis.in_watched_transaction("k", [](ruvia::redis_watched_transaction& tx) -> ruvia::task<std::int64_t> {
            const auto cur = co_await tx.command<std::optional<std::string>>("GET", "k");
            EXPECT_EQ(cur, std::optional<std::string>("11"));
            tx.queue().incr("k");
            co_return std::int64_t{12};
        });
        EXPECT_EQ(val_committed, std::optional<std::int64_t>(12));

        // 3 & 4. WATCH conflict -> false / std::nullopt
        const bool void_conflict = co_await redis.in_watched_transaction("k", [](ruvia::redis_watched_transaction& tx) -> ruvia::task<void> {
            tx.queue().set("k", "x");
            co_return;
        });
        EXPECT_FALSE(void_conflict);

        const auto val_conflict = co_await redis.in_watched_transaction("k", [](ruvia::redis_watched_transaction& tx) -> ruvia::task<int> {
            tx.queue().set("k", "x");
            co_return 99;
        });
        EXPECT_FALSE(val_conflict.has_value());

        // 5. Exception in callback sends UNWATCH and returns clean connection to pool
        EXPECT_THROW(
            (void)co_await redis.in_watched_transaction("k", [](ruvia::redis_watched_transaction& tx) -> ruvia::task<void> {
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
        (void)co_await redis.in_watched_transaction("k", [&](ruvia::redis_watched_transaction& tx) -> ruvia::task<void> {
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
        (void)co_await redis.in_watched_transaction("k", [&](ruvia::redis_watched_transaction& tx) -> ruvia::task<void> {
            peer.hold_next_reply();
            ruvia::task_scope scope(connected.worker());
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

TEST(Ruvia, redis_subscription_escaped_cold_task_and_moved_from_script_contracts) {
    using namespace std::chrono_literals;

    ruvia::redis_script script("return ARGV[1]");
    EXPECT_FALSE(script.empty());
    EXPECT_TRUE(static_cast<bool>(script));
    EXPECT_EQ(script.body(), "return ARGV[1]");
    EXPECT_EQ(script.sha1().size(), std::size_t{40});

    const ruvia::redis_script moved_target(std::move(script));
    EXPECT_FALSE(moved_target.empty());
    EXPECT_TRUE(script.empty());
    EXPECT_FALSE(static_cast<bool>(script));
    EXPECT_THROW((void)script.body(), std::logic_error);
    EXPECT_THROW((void)script.sha1(), std::logic_error);

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    redis_client_test::scripted_redis_peer peer({"+PONG\r\n"});
    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .pool_size_per_worker_ = 1,
                                              });

    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        EXPECT_THROW((void)redis.eval_script(script), std::logic_error);

        std::optional<ruvia::task<void>> escaped_subscribe;
        std::optional<ruvia::task<std::optional<ruvia::redis_pubsub_event>>> escaped_read;
        {
            auto sub = redis.subscription();
            escaped_subscribe.emplace(sub.subscribe("events"));
            escaped_read.emplace(sub.read());
        }
        // Destroying redis_subscription closes its own operation_scope; awaiting escaped cold tasks
        // throws std::logic_error without touching freed subscription state, while parent redis stays healthy.
        EXPECT_THROW((void)co_await std::move(*escaped_subscribe), std::logic_error);
        EXPECT_THROW((void)co_await std::move(*escaped_read), std::logic_error);
        co_await redis.ping();
    });
    peer.join();
}

TEST(Ruvia, redis_resp3_handshake_try_as_direct_unpack_and_protocol_validation) {
    using namespace std::chrono_literals;

    // 1. Invalid protocol_version_ enum value rejected synchronously at configuration time.
    {
        ruvia::event_loop_pool pool({.loop_count_ = 1});
        auto bad_cfg = ruvia::redis_config{
            .host_ = "127.0.0.1",
            .port_ = 6379,
            .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
            .protocol_version_ = static_cast<ruvia::redis_protocol_version>(99),
        };
        EXPECT_THROW((void)ruvia::redis_client(pool.loop(0), bad_cfg), std::invalid_argument);
        ruvia::test_app app;
        EXPECT_THROW(app.install(ruvia::use_redis(bad_cfg)), std::invalid_argument);
        pool.join();
    }

    // 2. HELLO rejection sanitizes untrusted server error text from exception message.
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto worker = ruvia::event_loop_attachment(io);
        redis_client_test::scripted_redis_peer peer({"-ERR sensitive-server-detail\r\n"});
        ruvia::redis_client client(worker.loop(), {
                                                      .host_ = "127.0.0.1",
                                                      .port_ = peer.port(),
                                                      .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                      .pool_size_per_worker_ = 1,
                                                      .protocol_version_ = ruvia::redis_protocol_version::resp3,
                                                  });
        bool sanitized = false;
        const auto run = [&]() -> ruvia::task<void> {
            try {
                co_await client.connect();
            } catch (const ruvia::redis_error& err) {
                sanitized = (err.code() == ruvia::backend_error_code::connect_failed) &&
                    (std::string_view(err.what()).find("sensitive-server-detail") == std::string_view::npos);
            }
            co_await client.shutdown();
        };
        ruvia::test::run_worker_tasks(worker, run());
        peer.join();
        EXPECT_TRUE(sanitized);
    }

    // 3. Exact AUTH -> HELLO 3 -> SELECT handshake order, RESP3 composite types, try_as<T>(), and command<T>().
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    redis_client_test::scripted_redis_peer peer({
        "+OK\r\n",                      // AUTH acl-user s3cr3t
        "%1\r\n$5\r\nproto\r\n:3\r\n",  // HELLO 3
        "+OK\r\n",                      // SELECT 2
        // RESP3 composite reply: map with boolean, double, big_number, verbatim_string, set, null
        "%6\r\n"
        "$4\r\nflag\r\n#t\r\n"
        "$5\r\nratio\r\n,3.5\r\n"
        "$3\r\nbig\r\n(12345\r\n"
        "$4\r\nverb\r\n=10\r\ntxt:hello!\r\n"
        "$4\r\ntags\r\n~2\r\n+a\r\n+b\r\n"
        "$4\r\nnone\r\n_\r\n",
        // command<std::unordered_map<std::string, std::int64_t>> direct unpack from RESP3 map:
        "%2\r\n$4\r\nhits\r\n:42\r\n$6\r\nmisses\r\n:7\r\n",
        // command<std::vector<std::string>> direct unpack from RESP3 set:
        "~2\r\n$5\r\nalpha\r\n$4\r\nbeta\r\n",
    });

    ruvia::redis_client client(worker.loop(), {
                                                  .host_ = "127.0.0.1",
                                                  .port_ = peer.port(),
                                                  .username_ = "acl-user",
                                                  .password_ = "s3cr3t",
                                                  .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
                                                  .database_ = 2,
                                                  .pool_size_per_worker_ = 1,
                                                  .protocol_version_ = ruvia::redis_protocol_version::resp3,
                                              });

    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});

        const auto composite = co_await redis.command("HGETALL", "meta");
        EXPECT_TRUE(composite.is_map());
        if (!composite.is_map() || composite.map().size() != 6) {
            ADD_FAILURE() << "expected 6-entry RESP3 map";
            co_return;
        }

        const auto& flag_val = composite.map()[0].value_;
        EXPECT_TRUE(flag_val.is_boolean());
        EXPECT_EQ(flag_val.try_as<bool>().value(), std::optional<bool>(true));
        EXPECT_FALSE(flag_val.try_as<std::int64_t>().has_value());
        EXPECT_EQ(flag_val.try_as<std::int64_t>().error().code(), ruvia::conversion_error::code_type::invalid_format);

        const auto& ratio_val = composite.map()[1].value_;
        EXPECT_TRUE(ratio_val.is_double());
        EXPECT_DOUBLE_EQ(ratio_val.try_as<double>().value().value(), 3.5);
        EXPECT_FALSE(ratio_val.try_as<std::int64_t>().has_value());

        const auto& big_val = composite.map()[2].value_;
        EXPECT_TRUE(big_val.is_big_number());
        EXPECT_EQ(big_val.try_as<std::int64_t>().value(), std::optional<std::int64_t>(12345));
        EXPECT_FALSE(big_val.try_as<std::int8_t>().has_value());
        EXPECT_EQ(big_val.try_as<std::int8_t>().error().code(), ruvia::conversion_error::code_type::out_of_range);

        const auto& verb_val = composite.map()[3].value_;
        EXPECT_TRUE(verb_val.is_verbatim_string());
        EXPECT_EQ(verb_val.verbatim_format(), "txt");
        EXPECT_EQ(verb_val.try_as<std::string_view>().value(), std::optional<std::string_view>("hello!"));

        const auto& set_val = composite.map()[4].value_;
        EXPECT_TRUE(set_val.is_set());
        EXPECT_EQ(set_val.set().size(), std::size_t{2});

        const auto& null_val = composite.map()[5].value_;
        EXPECT_TRUE(null_val.is_null());
        EXPECT_TRUE(null_val.try_as<std::int64_t>().has_value());
        if (null_val.try_as<std::int64_t>().has_value()) {
            EXPECT_FALSE(null_val.try_as<std::int64_t>().value().has_value());
        }

        const auto unpacked_map = co_await redis.command<std::unordered_map<std::string, std::int64_t>>("HGETALL", "counters");
        EXPECT_EQ(unpacked_map.size(), std::size_t{2});
        EXPECT_EQ(unpacked_map.at("hits"), 42);
        EXPECT_EQ(unpacked_map.at("misses"), 7);

        const auto unpacked_set = co_await redis.command<std::vector<std::string>>("SMEMBERS", "items");
        EXPECT_EQ(unpacked_set, (std::vector<std::string>{"alpha", "beta"}));
    });
    peer.join();

    ASSERT_GE(peer.commands().size(), std::size_t{3});
    EXPECT_EQ(peer.commands()[0], (std::vector<std::string>{"AUTH", "acl-user", "s3cr3t"}));
    EXPECT_EQ(peer.commands()[1], (std::vector<std::string>{"HELLO", "3"}));
    EXPECT_EQ(peer.commands()[2], (std::vector<std::string>{"SELECT", "2"}));
}

namespace {

struct non_movable_watched_cb final {
    non_movable_watched_cb() = default;
    non_movable_watched_cb(non_movable_watched_cb&&) = delete;
    ruvia::task<void> operator()(ruvia::redis_watched_transaction&) {
        co_return;
    }
};

struct move_only_watched_cb final {
    move_only_watched_cb() = default;
    move_only_watched_cb(move_only_watched_cb&&) = default;
    move_only_watched_cb(const move_only_watched_cb&) = delete;
    ruvia::task<int> operator()(ruvia::redis_watched_transaction&) {
        co_return 1;
    }
};

static_assert(!ruvia::redis_watched_callback<non_movable_watched_cb>);
static_assert(ruvia::redis_watched_callback<move_only_watched_cb>);

}  // namespace
