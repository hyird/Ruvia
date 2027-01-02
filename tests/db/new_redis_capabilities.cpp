#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db/redis_client_test_support.h"
#include "redis_test_harness.h"
#include "ruvia/byte_view.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_entity.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_repository.h"
#include "ruvia/redis_session.h"
#include "worker_task_fixture.h"

namespace new_redis_capabilities_test {
using namespace ruvia;
using namespace std::chrono_literals;
using redis_client_test::expect_redis_error;
using redis_client_test::with_live_redis_commands;
using redis_client_test::with_scripted_redis;

RUVIA_MODEL(sample_device_entity,
    RUVIA_REDIS_PREFIX("devices"),
    RUVIA_REDIS_INDEX("idx_devices"),
    RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK),
    RUVIA_REQUIRED_FIELD(display_name, std::string, RUVIA_REDIS_FIELD("name"), RUVIA_REDIS_TAG, RUVIA_REDIS_SORTABLE));

TEST(NewRedisCapabilities, LiveDisabledBlockingPoolAndRepositoryKeys) {
    const auto port = test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to run live Redis capability tests";
    }

    decltype(auto) io = test::new_test_io_context();
    worker_attachment attachment(io, {.queue_capacity_ = 16});
    redis_config config{
        .host_ = "127.0.0.1",
        .port_ = *port,
        .tls_ = {.mode_ = client_tls_mode::disabled},
        .pool_size_per_worker_ = 1,
        .blocking_pool_size_per_worker_ = 0,
    };
    redis_client client(attachment.worker(), config);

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
        const auto repo_copy = repo;
        const auto id = test::isolated_name("dev-42");
        EXPECT_EQ(repo.key_prefix(), "devices:");
        EXPECT_EQ(repo.index_name(), "idx_devices");
        EXPECT_EQ(repo_copy.entity_key(id), "devices:" + id);
    });
}

TEST(NewRedisCapabilities, LiveIncrWithExpirePreservesInt64AndExistingExpiry) {
    with_live_redis_commands([](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        const auto key = test::isolated_name("ruvia:test:incr_with_expire");
        EXPECT_THROW((void)redis_incr_with_expire(redis, key, 0ms), std::invalid_argument);
        EXPECT_THROW((void)redis_incr_with_expire(redis, key, -5ms), std::invalid_argument);

        (void)co_await redis.del(key);
        constexpr std::int64_t large = (std::int64_t{1} << 53) + 1;
        EXPECT_EQ(co_await redis_incr_with_expire(redis, key, 30s, large), large);
        EXPECT_EQ(co_await redis.get(key), std::to_string(large));
        const auto initial = co_await redis.pttl(key);
        EXPECT_EQ(initial.state(), redis_ttl_state::expiring);
        EXPECT_TRUE(initial.remaining() > 0ms && initial.remaining() <= 30s);

        EXPECT_EQ(co_await redis_incr_with_expire(redis, key, 1h, 2), large + 2);
        const auto retained = co_await redis.pttl(key);
        EXPECT_EQ(retained.state(), redis_ttl_state::expiring);
        EXPECT_TRUE(retained.remaining() > 0ms && retained.remaining() <= initial.remaining());

        constexpr auto minimum = (std::numeric_limits<std::int64_t>::min)();
        (void)co_await redis.set(key, std::to_string(minimum));
        EXPECT_EQ(co_await redis_incr_with_expire(redis, key, 30s), minimum + 1);
        EXPECT_EQ((co_await redis.pttl(key)).state(), redis_ttl_state::expiring);
        EXPECT_EQ(co_await redis_incr_with_expire(redis, key, 30s, -1), minimum);
        co_await expect_redis_error(redis_incr_with_expire(redis, key, 30s, -1), backend_error_code::command_failed);
        EXPECT_EQ(co_await redis.get(key), std::to_string(minimum));
        (void)co_await redis.del(key);
    });
}

TEST(NewRedisCapabilities, IncrWithExpireRejectsMalformedCounterReplies) {
    with_scripted_redis({"$2\r\n1x\r\n", "$19\r\n9223372036854775808\r\n", "$-1\r\n", "+1\r\n"}, [](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        const auto key = test::isolated_name("ruvia:test:malformed_counter");
        for (int i = 0; i < 4; ++i) {
            co_await expect_redis_error(redis_incr_with_expire(redis, key, 30s), backend_error_code::protocol_error);
        }
    });
}

TEST(NewRedisCapabilities, SessionMutationRejectsInvalidCounts) {
    (void)with_scripted_redis({":2\r\n", ":-1\r\n", ":2\r\n", ":0\r\n"}, [](redis_client& ready) -> task<void> {
        const auto store = make_redis_session_store(ready.executor());
        const std::string first(48, 'a'), second(48, 'b');
        co_await expect_redis_error(store->rotate(first, second, "payload", 30s), backend_error_code::protocol_error);
        co_await expect_redis_error(store->destroy(first), backend_error_code::protocol_error);
        co_await expect_redis_error(store->destroy(first), backend_error_code::protocol_error);
        EXPECT_FALSE(co_await store->destroy(first));
    });
}

TEST(NewRedisCapabilities, RedisValueSpecialFloatsByteViewAndStructuredErrors) {
    (void)with_scripted_redis(
        {"$3\r\ninf\r\n", "$4\r\n+inf\r\n", "$4\r\n-inf\r\n", "$3\r\nnan\r\n", "$3\r\ninf\r\n", std::string("$4\r\na\0bc\r\n", 10), "$-1\r\n", ":42\r\n"},
        [](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        const auto v_inf = co_await redis.command("GET", "k");
        const auto v_pinf = co_await redis.command("GET", "k");
        const auto v_ninf = co_await redis.command("GET", "k");
        const auto v_nan = co_await redis.command("GET", "k");
        const auto direct_inf = co_await redis.command<double>("GET", "k");

        const auto d_inf = v_inf.try_as<double>();
        EXPECT_TRUE(d_inf.has_value() && d_inf->has_value());
        if (d_inf.has_value() && d_inf->has_value()) {
            EXPECT_TRUE(std::isinf(**d_inf) && **d_inf > 0.0);
        }
        EXPECT_TRUE(std::isinf(direct_inf) && direct_inf > 0.0);

        const auto f_pinf = v_pinf.try_as<float>();
        EXPECT_TRUE(f_pinf.has_value() && f_pinf->has_value());
        if (f_pinf.has_value() && f_pinf->has_value()) {
            EXPECT_TRUE(std::isinf(**f_pinf) && **f_pinf > 0.0F);
        }

        const auto d_ninf = v_ninf.as<double>();
        EXPECT_TRUE(d_ninf.has_value());
        if (d_ninf.has_value()) {
            EXPECT_TRUE(std::isinf(*d_ninf) && *d_ninf < 0.0);
        }

        const auto d_nan = v_nan.try_as<double>();
        EXPECT_TRUE(d_nan.has_value() && d_nan->has_value());
        if (d_nan.has_value() && d_nan->has_value()) {
            EXPECT_TRUE(std::isnan(**d_nan));
        }

        const auto v_bin = co_await redis.command("GET", "bin");
        const auto raw = v_bin.raw_bytes();
        EXPECT_TRUE(raw.has_value());
        if (raw.has_value()) {
            EXPECT_EQ(as_chars(*raw), std::string_view("a\0bc", 4));
        }
        const auto bv = v_bin.as<byte_view>();
        EXPECT_TRUE(bv.has_value());
        if (bv.has_value()) {
            EXPECT_EQ(as_chars(*bv), std::string_view("a\0bc", 4));
        }

        const auto v_null = co_await redis.command("GET", "missing");
        EXPECT_FALSE(v_null.raw_bytes().has_value());
        const auto null_bv = v_null.try_as<byte_view>();
        EXPECT_TRUE(null_bv.has_value() && !null_bv->has_value());

        const auto v_int = co_await redis.command("INCR", "n");
        EXPECT_FALSE(v_int.raw_bytes().has_value());
        EXPECT_FALSE(v_int.try_as<byte_view>().has_value());
        EXPECT_THROW((void)v_int.as<byte_view>(), conversion_error);
    });

    // Structured redis_error_kind + server_prefix classification.
    struct error_case {
        std::string_view message;
        redis_error_kind expected_kind;
        std::string_view expected_prefix;
    };
    const std::array cases{
        error_case{"WRONGTYPE Operation against a key holding the wrong kind of value", redis_error_kind::wrong_type, "WRONGTYPE"},
        error_case{"NOSCRIPT No matching script. Please use EVAL.", redis_error_kind::no_script, "NOSCRIPT"},
        error_case{"MOVED 3999 127.0.0.1:6381", redis_error_kind::moved, "MOVED"},
        error_case{"ASK 3999 127.0.0.1:6381", redis_error_kind::ask, "ASK"},
        error_case{"NOAUTH Authentication required.", redis_error_kind::no_auth, "NOAUTH"},
        error_case{"OOM command not allowed when used memory > 'maxmemory'.", redis_error_kind::oom, "OOM"},
        error_case{"READONLY You can't write against a read only replica.", redis_error_kind::readonly, "READONLY"},
        error_case{"BUSYGROUP Consumer Group name already exists", redis_error_kind::busy_group, "BUSYGROUP"},
        error_case{"NOGROUP No such key or consumer group", redis_error_kind::no_group, "NOGROUP"},
        error_case{"redis transaction reply 2: WRONGTYPE bad type", redis_error_kind::wrong_type, "WRONGTYPE"},
        error_case{"ERR syntax error", redis_error_kind::other, "ERR"},
    };
    for (const auto& item : cases) {
        const redis_error err(backend_error_code::command_failed, item.message);
        EXPECT_EQ(err.kind(), item.expected_kind) << item.message;
        EXPECT_EQ(err.server_prefix(), item.expected_prefix) << item.message;
    }
    const redis_error timeout_err(backend_error_code::timeout, "timed out");
    EXPECT_EQ(timeout_err.kind(), redis_error_kind::timeout);
    EXPECT_EQ(redis_error(backend_error_code::io_error, "eof").kind(), redis_error_kind::connection_lost);
    EXPECT_EQ(redis_error(backend_error_code::protocol_error, "bad").kind(), redis_error_kind::protocol_mismatch);
    EXPECT_FALSE(timeout_err.server_prefix().has_value());
}

TEST(NewRedisCapabilities, TypedEvalScriptDirectUnpackAndNoscriptFallback) {
    const redis_script script("return {KEYS[1], ARGV[1]}");
    const auto cmds = with_scripted_redis(
        {"-NOSCRIPT No matching script.\r\n", ":42\r\n", "*2\r\n$2\r\nk1\r\n$2\r\nv1\r\n", "-WRONGTYPE bad key\r\n"},
        [&script](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        EXPECT_EQ(co_await redis.eval_script<std::int64_t>(script, {"k1"}, {"v1"}), 42);
        const auto items = co_await redis.eval_script<std::vector<std::string>>(script, {"k1"}, {"v1"});
        EXPECT_EQ(items, (std::vector<std::string>{"k1", "v1"}));
        try {
            (void)co_await redis.eval_script<std::int64_t>(script, {"k1"}, {"v1"});
            ADD_FAILURE() << "expected WRONGTYPE";
        } catch (const redis_error& err) {
            EXPECT_EQ(err.code(), backend_error_code::command_failed);
            EXPECT_EQ(err.kind(), redis_error_kind::wrong_type);
            EXPECT_EQ(err.server_prefix(), "WRONGTYPE");
        }
    });
    ASSERT_EQ(cmds.size(), 4U);
    EXPECT_EQ(cmds[0][0], "EVALSHA");
    EXPECT_EQ(cmds[1][0], "EVAL");
    EXPECT_EQ(cmds[2][0], "EVALSHA");
    EXPECT_EQ(cmds[3][0], "EVALSHA");
}

TEST(NewRedisCapabilities, PipelineSizeEmptyClearAndWatchedTxExecRetryDiscard) {
    // 1. redis_pipeline / redis_transaction size(), empty(), clear()
    (void)with_scripted_redis({"+OK\r\n", "$3\r\nval\r\n", "+OK\r\n", "+QUEUED\r\n", "*1\r\n:5\r\n"}, [](redis_client& ready) -> task<void> {
        const auto redis = ready.executor();
        auto pipe = redis.pipeline();
        EXPECT_TRUE(pipe.empty());
        EXPECT_EQ(pipe.size(), 0U);
        pipe.set("a", "1").get("a");
        EXPECT_FALSE(pipe.empty());
        EXPECT_EQ(pipe.size(), 2U);
        pipe.clear();
        EXPECT_TRUE(pipe.empty());
        EXPECT_EQ(pipe.size(), 0U);
        pipe.set("k", "val").get("k");
        EXPECT_EQ(pipe.size(), 2U);
        const auto [sr, gv] = co_await std::move(pipe).exec_as<redis_set_result, std::optional<std::string>>();
        EXPECT_TRUE(sr.applied() && gv == "val");

        auto tx = redis.multi();
        EXPECT_TRUE(tx.empty());
        tx.set("x", "1");
        EXPECT_EQ(tx.size(), 1U);
        tx.clear();
        EXPECT_TRUE(tx.empty());
        tx.incr("n");
        const auto [n] = co_await std::move(tx).exec_as<std::int64_t>();
        EXPECT_EQ(n, 5);
    });

    // 2. redis_watch_session explicit exec(), exec_as(), exec_each(), discard(), and retry policy
    std::uint32_t attempts = 0;
    const auto cmds = with_scripted_redis(
        {
            // Attempt 1 (conflict): WATCH -> GET -> MULTI -> QUEUED -> QUEUED -> EXEC(nil)
            "+OK\r\n",
            "$1\r\n1\r\n",
            "+OK\r\n",
            "+QUEUED\r\n",
            "+QUEUED\r\n",
            "*-1\r\n",
            // Attempt 2 (commit): WATCH -> GET -> MULTI -> QUEUED -> QUEUED -> EXEC([+OK, :42])
            "+OK\r\n",
            "$1\r\n2\r\n",
            "+OK\r\n",
            "+QUEUED\r\n",
            "+QUEUED\r\n",
            "*2\r\n+OK\r\n:42\r\n",
            // Explicit exec_each: WATCH -> MULTI -> QUEUED -> QUEUED -> EXEC([:10, :20])
            "+OK\r\n",
            "+OK\r\n",
            "+QUEUED\r\n",
            "+QUEUED\r\n",
            "*2\r\n:10\r\n:20\r\n",
            // Explicit discard (must NOT retry even with max_retries_ > 0): WATCH -> UNWATCH
            "+OK\r\n",
            "+OK\r\n",
        },
        [&attempts](redis_client& ready) -> task<void> {
        const auto redis = ready.executor().with_options({.timeout_ = 5s});
        EXPECT_THROW((void)redis.in_watched_transaction("k", [](redis_watch_session&) -> task<void> {
            co_return;
        }, {.retry_delay_ = -1ms}),
            std::invalid_argument);

        const auto committed = co_await redis.in_watched_transaction(
            {"k", "counter"},
            [&attempts](redis_watch_session& tx) -> task<std::int64_t> {
            ++attempts;
            const auto current = co_await tx.get("k");
            EXPECT_TRUE(current.has_value());
            tx.queue().set("k", "next").incr("counter");
            EXPECT_EQ(tx.queue().size(), 2U);
            const auto replies = co_await tx.exec_as<redis_set_result, std::int64_t>();
            if (!replies) {
                co_return 0;
            }
            EXPECT_TRUE(std::get<0>(*replies).applied());
            EXPECT_THROW((void)tx.exec(), std::logic_error);
            co_return std::get<1>(*replies);
        },
            {.max_retries_ = 2, .retry_delay_ = 0ms});
        EXPECT_EQ(attempts, 2U);
        EXPECT_EQ(committed, std::optional<std::int64_t>(42));

        const auto each_res = co_await redis.in_watched_transaction("k", [](redis_watch_session& tx) -> task<std::vector<std::int64_t>> {
            tx.queue().incr("a").incr("b");
            auto vals = co_await tx.exec_each<std::int64_t>();
            EXPECT_TRUE(vals.has_value());
            co_return vals.value_or(std::vector<std::int64_t>{});
        });
        EXPECT_EQ(each_res, (std::optional<std::vector<std::int64_t>>({10, 20})));

        std::uint32_t discard_attempts = 0;
        const auto discarded = co_await redis.in_watched_transaction(
            "k",
            [&discard_attempts](redis_watch_session& tx) -> task<int> {
            ++discard_attempts;
            tx.queue().set("k", "never");
            co_await tx.discard();
            EXPECT_THROW((void)tx.discard(), std::logic_error);
            co_return 123;
        },
            {.max_retries_ = 3, .retry_delay_ = 0ms});
        EXPECT_EQ(discard_attempts, 1U);
        EXPECT_FALSE(discarded.has_value());
    });
    EXPECT_EQ(cmds.back(), (std::vector<std::string>{"UNWATCH"}));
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

        // Typed eval_script<T> live roundtrip.
        const auto live_val = co_await redis.eval_script<std::int64_t>(add, {key}, {"9"});
        EXPECT_EQ(live_val, 9);
        (void)co_await redis.del(key);

        // Live watched transaction with explicit exec_as() returning EXEC replies.
        const auto watch_key = test::isolated_name("ruvia:test:watch_exec");
        (void)co_await redis.set(watch_key, "10");
        const auto updated = co_await redis.in_watched_transaction(watch_key, [&watch_key](redis_watch_session& tx) -> task<std::int64_t> {
            const auto before = co_await tx.get(watch_key);
            EXPECT_EQ(before, "10");
            tx.queue().incr_by(watch_key, 5).get(watch_key);
            const auto replies = co_await tx.exec_as<std::int64_t, std::optional<std::string>>();
            EXPECT_TRUE(replies.has_value());
            if (!replies) {
                co_return 0;
            }
            EXPECT_EQ(std::get<1>(*replies), "15");
            co_return std::get<0>(*replies);
        });
        EXPECT_EQ(updated, std::optional<std::int64_t>(15));
        (void)co_await redis.del(watch_key);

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
