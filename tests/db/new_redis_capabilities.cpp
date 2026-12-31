#include <array>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db/redis_client_test_support.h"
#include "redis_test_harness.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_entity.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_repository.h"
#include "worker_task_fixture.h"

namespace new_redis_capabilities_test {
using namespace ruvia;
using namespace std::chrono_literals;
using redis_client_test::expect_redis_error;
using redis_client_test::with_live_redis_commands;

RUVIA_REDIS_ENTITY(sample_device_entity, "devices",
    RUVIA_REDIS_COLUMN(id, model_string, redis_column_options{.primary_key_ = true}),
    RUVIA_REDIS_COLUMN(name, std::string));

TEST(NewRedisCapabilities, LiveDisabledBlockingPoolAndRepositoryKeys) {
    const auto port = test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to run live Redis capability tests";
    }

    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io, {.queue_capacity_ = 16});
    redis_config config{
        .host_ = "127.0.0.1",
        .port_ = *port,
        .tls_ = {.mode_ = client_tls_mode::disabled},
        .pool_size_per_worker_ = 1,
        .blocking_pool_size_per_worker_ = 0,
    };
    redis_client client(attachment.loop(), config);

    test::drive_backend_client(attachment, client, [](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        const auto key = test::isolated_name("ruvia:test:zero_block");
        (void)co_await redis.set(key, "ok");
        EXPECT_EQ(co_await redis.get(key), "ok");
        (void)co_await redis.del(key);
        try {
            (void)co_await redis.blpop(key, redis_block_wait::for_duration(1s));
            ADD_FAILURE() << "expected a disabled blocking pool";
        } catch (const redis_error& err) {
            EXPECT_EQ(err.code(), backend_error_code::not_configured);
        }

        const auto repo = redis.repository<sample_device_entity>();
        const auto id = test::isolated_name("dev-42");
        EXPECT_EQ(repo.key_prefix(), "devices:");
        EXPECT_EQ(repo.entity_key(id), "devices:" + id);
    });
}

TEST(NewRedisCapabilities, LiveIncrWithExpirePreservesInt64AndExistingExpiry) {
    with_live_redis_commands([](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        const auto key = test::isolated_name("ruvia:test:incr_with_expire");
        EXPECT_THROW((void)redis.incr_with_expire(key, 0ms), std::invalid_argument);
        EXPECT_THROW((void)redis.incr_with_expire(key, -5ms), std::invalid_argument);

        (void)co_await redis.del(key);
        constexpr std::int64_t large = (std::int64_t{1} << 53) + 1;
        EXPECT_EQ(co_await redis.incr_with_expire(key, 30s, large), large);
        EXPECT_EQ(co_await redis.get(key), std::to_string(large));
        const auto initial = co_await redis.pttl(key);
        EXPECT_EQ(initial.state(), redis_ttl_state::expiring);
        EXPECT_TRUE(initial.remaining() > 0ms && initial.remaining() <= 30s);

        EXPECT_EQ(co_await redis.incr_with_expire(key, 1h, 2), large + 2);
        const auto retained = co_await redis.pttl(key);
        EXPECT_EQ(retained.state(), redis_ttl_state::expiring);
        EXPECT_TRUE(retained.remaining() > 0ms && retained.remaining() <= initial.remaining());

        constexpr auto minimum = (std::numeric_limits<std::int64_t>::min)();
        (void)co_await redis.set(key, std::to_string(minimum));
        EXPECT_EQ(co_await redis.incr_with_expire(key, 30s), minimum + 1);
        EXPECT_EQ((co_await redis.pttl(key)).state(), redis_ttl_state::expiring);
        EXPECT_EQ(co_await redis.incr_with_expire(key, 30s, -1), minimum);
        co_await expect_redis_error(redis.incr_with_expire(key, 30s, -1), backend_error_code::command_failed);
        EXPECT_EQ(co_await redis.get(key), std::to_string(minimum));
        (void)co_await redis.del(key);
    });
}

TEST(NewRedisCapabilities, IncrWithExpireRejectsMalformedCounterReplies) {
    redis_client_test::with_scripted_redis({"$2\r\n1x\r\n", "$19\r\n9223372036854775808\r\n", "$-1\r\n"}, [](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        const auto key = test::isolated_name("ruvia:test:malformed_counter");
        for (int i = 0; i < 3; ++i) {
            co_await expect_redis_error(redis.incr_with_expire(key, 30s), backend_error_code::protocol_error);
        }
    });
}

TEST(NewRedisCapabilities, LivePipelineScriptPreservesSameKeyOrderColdAndWarm) {
    with_live_redis_commands([](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        const auto key = test::isolated_name("ruvia:test:pipe_script_counter");
        // The cache outlives the process, including repeated runs with the same PID.
        const redis_script add("return redis.call('INCRBY', KEYS[1], ARGV[1]) -- " + key + ":" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        const std::array<std::string_view, 1> keys{key}, seven{"7"}, five{"5"};
        for (const bool warm : {false, true}) {
            const auto cached = co_await redis.script_exists(add.sha1());
            EXPECT_EQ(cached, std::vector<bool>{warm});
            auto pipe = redis.pipeline();
            pipe.set(key, "1");
            pipe.eval_script(add, keys, seven).get(key);
            pipe.eval_script(add, keys, five).get(key);
            pipe.del(key);
            const auto [seed, first, after_first, second, after_second, removed] = co_await std::move(pipe).exec_as<redis_set_result, redis_value, std::optional<std::string>, redis_value, std::optional<std::string>, std::int64_t>();
            EXPECT_TRUE(seed.applied());
            EXPECT_EQ(first.integer(), 8);
            EXPECT_EQ(after_first, "8");
            EXPECT_EQ(second.integer(), 13);
            EXPECT_EQ(after_second, "13");
            EXPECT_EQ(removed, 1);
        }

        // Batch collection commands: sadd/srem, lpush/rpush, hdel, zadd/zrem.
        const auto set_k = test::isolated_name("ruvia:test:batch_set");
        const auto list_k = test::isolated_name("ruvia:test:batch_list");
        const auto hash_k = test::isolated_name("ruvia:test:batch_hash");
        const auto zset_k = test::isolated_name("ruvia:test:batch_zset");
        EXPECT_EQ(co_await redis.sadd(set_k, "m1", "m2", "m3"), 3);
        EXPECT_EQ(co_await redis.srem(set_k, "m1", "m3"), 2);
        EXPECT_EQ(co_await redis.scard(set_k), 1);

        EXPECT_EQ(co_await redis.rpush(list_k, "a", "b"), 2);
        EXPECT_EQ(co_await redis.lpush(list_k, "z", "y"), 4);
        EXPECT_EQ(co_await redis.lrange(list_k, 0, -1), (std::vector<std::string>{"y", "z", "a", "b"}));

        EXPECT_EQ(co_await redis.hset(hash_k, "f1", "1", "f2", "2", "f3", "3"), 3);
        EXPECT_EQ(co_await redis.hdel(hash_k, "f1", "f3"), 2);
        EXPECT_EQ(co_await redis.hlen(hash_k), 1);

        const std::array<std::pair<double, std::string_view>, 3> zitems{{{1.0, "one"}, {2.0, "two"}, {3.0, "three"}}};
        EXPECT_EQ(co_await redis.zadd(zset_k, zitems), 3);
        EXPECT_EQ(co_await redis.zrem(zset_k, "one", "three"), 2);
        EXPECT_EQ(co_await redis.zcard(zset_k), 1);

        (void)co_await redis.del(set_k, list_k, hash_k, zset_k);
    });
}

}  // namespace new_redis_capabilities_test
