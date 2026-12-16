#include <array>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "redis_test_harness.h"
#include "ruvia/redis_executor.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "web/db/redis_client_test_support.h"
#include "web/db/redis_peer.h"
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

using ruvia::test::redis_bulk_reply;

TEST(Ruvia, redis_raw_stream_reads_accept_size_limits_and_reordered_group) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    const std::string stream_reply = "*1\r\n*2\r\n$6\r\nstream\r\n*1\r\n*2\r\n$3\r\n1-0\r\n*2\r\n$5\r\nfield\r\n$5\r\nvalue\r\n";
    scripted_redis_peer peer({stream_reply, stream_reply, "+PONG\r\n"});
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
    auto config = ruvia::test::redis_peer_config(peer.port());
    config.command_timeout_ = 2s;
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

void append_transaction_replies(std::vector<std::string>& wire, std::span<const std::string_view> replies) {
    wire.emplace_back("+OK\r\n");
    wire.insert(wire.end(), replies.size(), "+QUEUED\r\n");
    auto& executed = wire.emplace_back("*" + std::to_string(replies.size()) + "\r\n");
    for (const auto reply : replies) {
        executed.append(reply);
    }
}

void expect_batch_commands(std::span<const std::vector<std::string>> commands, std::span<const std::vector<std::string>> expected, std::size_t batches_before_multi) {
    ASSERT_EQ(commands.size(), (batches_before_multi + 1) * expected.size() + 2);
    std::size_t index = 0;
    for (std::size_t batch = 0; batch <= batches_before_multi; ++batch) {
        if (batch == batches_before_multi) {
            EXPECT_EQ(commands[index++], (std::vector<std::string>{"MULTI"}));
        }
        for (const auto& command : expected) {
            EXPECT_EQ(commands[index++], command);
        }
    }
    EXPECT_EQ(commands[index], (std::vector<std::string>{"EXEC"}));
}

TEST(Ruvia, redis_typed_commands_preserve_arguments_across_direct_pipeline_and_transaction) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    constexpr std::array<std::string_view, 5> command_replies{":1\r\n", ":2\r\n", "*1\r\n$5\r\nentry\r\n", ":1\r\n", "*1\r\n$6\r\nmember\r\n"};
    std::vector<std::string> replies(command_replies.begin(), command_replies.end());
    for (const auto reply : command_replies) {
        replies.emplace_back(reply);
    }
    append_transaction_replies(replies, command_replies);
    scripted_redis_peer peer(std::move(replies));
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
    const std::vector<std::vector<std::string>> expected{
        {"INCRBY", key, "-9223372036854775808"},
        {"DECRBY", key, "9223372036854775807"},
        {"LRANGE", key, "-9223372036854775808", "9223372036854775807"},
        {"ZADD", key, "-inf", member},
        {"ZRANGE", key, "9223372036854775807", "-9223372036854775808"},
    };
    expect_batch_commands(peer.commands(), expected, 2);
}

// Batches carry the whole typed command table, not a hand-picked subset: these
// commands once existed only on the executor.
TEST(Ruvia, redis_batches_queue_the_full_typed_command_table) {
    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    constexpr std::array<std::string_view, 4> command_replies{"*2\r\n$1\r\nv\r\n$-1\r\n", ":1\r\n", "*1\r\n$1\r\nf\r\n", "$1\r\nx\r\n"};
    std::vector<std::string> replies(command_replies.begin(), command_replies.end());
    append_transaction_replies(replies, command_replies);
    scripted_redis_peer peer(std::move(replies));
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
    const std::vector<std::vector<std::string>> expected{
        {"MGET", "a", "b"},
        {"EXPIRE", "a", "30"},
        {"HMGET", "h", "f"},
        {"LINDEX", "l", "-1"},
    };
    expect_batch_commands(peer.commands(), expected, 1);
}

TEST(Ruvia, redis_pipeline_and_transaction_preserve_nil_empty_and_error_reply_slots) {
    std::array<std::string_view, 8> batch_replies{
        "+OK\r\n",
        "-WRONGTYPE Operation against a key holding the wrong kind of value\r\n",
        "$-1\r\n",
        "+OK\r\n",
        "$0\r\n\r\n",
        "*0\r\n",
        "*3\r\n$0\r\n\r\n$-1\r\n$5\r\nvalue\r\n",
        ":1\r\n",
    };
    std::vector<std::string> wire(batch_replies.begin(), batch_replies.end());
    wire.emplace_back("$1\r\n1\r\n");
    batch_replies.back() = ":2\r\n";
    append_transaction_replies(wire, batch_replies);
    wire.emplace_back("$1\r\n2\r\n");

    decltype(auto) io_context = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io_context);
    scripted_redis_peer peer(std::move(wire));
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
    scripted_redis_peer peer({
        ":1\r\n",
        "$3\r\ninf\r\n",
        "$4\r\n-inf\r\n",
        "*4\r\n$1\r\na\r\n$4\r\n-inf\r\n$1\r\nb\r\n$3\r\ninf\r\n",
        ":2\r\n",
        "$3\r\nnan\r\n",
        "$5\r\n1e999\r\n",
    });
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
        EXPECT_EQ(commands[0], (std::vector<std::string>{"ZADD", "scores", "+inf", "b"}));
        EXPECT_EQ(commands[4], (std::vector<std::string>{"ZCOUNT", "scores", "-inf", "+inf"}));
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
    scripted_redis_peer peer({
        "*2\r\n*1\r\n" + bulk_value + ":42\r\n",
        ":7\r\n",
        group_reply,
        "*0\r\n",
        "*2\r\n$2\r\n12\r\n*2\r\n" + redis_bulk_reply(key_name) + "$6\r\nsecond\r\n",
        "*2\r\n$1\r\n0\r\n*0\r\n",
        "*2\r\n$1\r\n0\r\n*2\r\n" + bulk_field + bulk_value,
        "*2\r\n$1\r\n5\r\n*2\r\n" + redis_bulk_reply(std::string(120, 'x')) + redis_bulk_reply(std::string(120, 'y')),
        "*2\r\n$1\r\n9\r\n*2\r\n" + redis_bulk_reply(member_name) + "$3\r\n1.5\r\n",
        "*2\r\n$1\r\n0\r\n*2\r\n" + redis_bulk_reply(std::string(120, 'z')) + "$3\r\n2.5\r\n",
    });
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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

template <typename result_type>
ruvia::task<void> rejects_protocol(ruvia::task<result_type> operation) {
    bool rejected = false;
    try {
        (void)co_await std::move(operation);
    } catch (const ruvia::redis_error& error) {
        rejected = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(rejected);
}

TEST(Ruvia, redis_string_array_replies_reject_nil_elements) {
    // LRANGE positions and set members are never nil; dropping one would
    // silently shorten or shift the result.
    scripted_redis_peer peer({"*3\r\n$1\r\na\r\n$-1\r\n$1\r\nc\r\n", "*1\r\n$-1\r\n", "*2\r\n$1\r\n0\r\n*1\r\n$-1\r\n", "$1\r\nv\r\n"});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        auto redis = connected.executor();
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
    scripted_redis_peer peer({redis_bulk_reply(text), "$0\r\n\r\n", "$-1\r\n"});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
    scripted_redis_peer peer({
        bulk_payload,
        bulk_payload,
        bulk_payload,
        array({bulk_payload, "$-1\r\n", "$0\r\n\r\n"}),
        array({bulk_payload, bulk_key}),
        fields,
        scored,
        scan(array({bulk_key, bulk_payload})),
        scan(fields),
        scan(scored),
        stream(fields),
        array({bulk_payload, ":1\r\n"}),
        scan(array({bulk_key})),
        stream(array({bulk_key})),
        bulk_payload,
        ":1\r\n",
        "$-1\r\n",
    });
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
        ruvia::test::redis_bulk_reply(expected_str),
        "-" + expected_err + "\r\n",
        "*1\r\n" + ruvia::test::redis_bulk_reply(expected_str),
    });
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));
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

template <typename result_type>
static ruvia::task<void> expect_conversion(ruvia::task<result_type> reply, ruvia::conversion_error::code_type expected) {
    try {
        (void)co_await std::move(reply);
        ADD_FAILURE() << "expected a floating-point conversion error";
    } catch (const ruvia::conversion_error& error) {
        EXPECT_EQ(error.code(), expected);
    }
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
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port(), ruvia::redis_protocol_version::resp3));
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        using enum ruvia::conversion_error::code_type;
        const auto check_overflow = [](const ruvia::redis_value& value) {
            try {
                (void)value.as<float>();
                ADD_FAILURE() << "expected out_of_range converting a RESP3 double to float";
            } catch (const ruvia::conversion_error& error) {
                EXPECT_EQ(error.code(), out_of_range);
            }
        };
        const auto pos_val = co_await redis.command("ZSCORE", "s", "m1");
        EXPECT_TRUE(pos_val.is_double());
        EXPECT_DOUBLE_EQ(pos_val.as<double>().value(), 1e40);
        check_overflow(pos_val);
        const auto neg_val = co_await redis.command("ZSCORE", "s", "m2");
        check_overflow(neg_val);
        co_await expect_conversion(redis.command<float>("ZSCORE", "s", "m3"), out_of_range);
        co_await expect_conversion(redis.command<std::optional<float>>("ZSCORE", "s", "m4"), out_of_range);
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
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port(), ruvia::redis_protocol_version::resp3));
    ruvia::test::drive_backend_client(worker, client, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        co_await expect_conversion(redis.command<float>("GET", "malformed"), invalid_format);
        co_await expect_conversion(redis.command<float>("GET", "overflow"), out_of_range);
        co_await expect_conversion(redis.command<float>("GET", "underflow"), out_of_range);
        co_await expect_conversion(redis.command<float>("GET", "trailing"), invalid_format);

        co_await expect_conversion(redis.command<std::vector<double>>("LRANGE", "boolean", "0", "-1"), invalid_format);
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

TEST(Ruvia, redis_resp3_handshake_try_as_direct_unpack_and_protocol_validation) {
    using namespace std::chrono_literals;

    // 1. Invalid protocol_version_ enum value rejected synchronously at configuration time.
    {
        ruvia::worker_pool pool({.loop_count_ = 1});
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
        ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port(), ruvia::redis_protocol_version::resp3));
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

    auto config = ruvia::test::redis_peer_config(peer.port(), ruvia::redis_protocol_version::resp3);
    config.username_ = "acl-user";
    config.password_ = "s3cr3t";
    config.database_ = 2;
    ruvia::redis_client client(worker.loop(), config);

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
        const auto flag_integer = flag_val.try_as<std::int64_t>();
        EXPECT_FALSE(flag_integer.has_value());
        EXPECT_EQ(flag_integer.error().code(), ruvia::conversion_error::code_type::invalid_format);

        const auto& ratio_val = composite.map()[1].value_;
        EXPECT_TRUE(ratio_val.is_double());
        EXPECT_DOUBLE_EQ(ratio_val.try_as<double>().value().value(), 3.5);
        EXPECT_FALSE(ratio_val.try_as<std::int64_t>().has_value());

        const auto& big_val = composite.map()[2].value_;
        EXPECT_TRUE(big_val.is_big_number());
        EXPECT_EQ(big_val.try_as<std::int64_t>().value(), std::optional<std::int64_t>(12345));
        const auto small_integer = big_val.try_as<std::int8_t>();
        EXPECT_FALSE(small_integer.has_value());
        EXPECT_EQ(small_integer.error().code(), ruvia::conversion_error::code_type::out_of_range);

        const auto& verb_val = composite.map()[3].value_;
        EXPECT_TRUE(verb_val.is_verbatim_string());
        EXPECT_EQ(verb_val.verbatim_format(), "txt");
        EXPECT_EQ(verb_val.try_as<std::string_view>().value(), std::optional<std::string_view>("hello!"));

        const auto& set_val = composite.map()[4].value_;
        EXPECT_TRUE(set_val.is_set());
        EXPECT_EQ(set_val.set().size(), std::size_t{2});

        const auto& null_val = composite.map()[5].value_;
        EXPECT_TRUE(null_val.is_null());
        const auto null_integer = null_val.try_as<std::int64_t>();
        EXPECT_TRUE(null_integer.has_value());
        if (null_integer.has_value()) {
            EXPECT_FALSE(null_integer.value().has_value());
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
    ruvia::task<void> operator()(ruvia::redis_watch_session&) {
        co_return;
    }
};

struct move_only_watched_cb final {
    move_only_watched_cb() = default;
    move_only_watched_cb(move_only_watched_cb&&) = default;
    move_only_watched_cb(const move_only_watched_cb&) = delete;
    ruvia::task<int> operator()(ruvia::redis_watch_session&) {
        co_return 1;
    }
};

static_assert(!ruvia::redis_watched_callback<non_movable_watched_cb>);
static_assert(ruvia::redis_watched_callback<move_only_watched_cb>);

}  // namespace
