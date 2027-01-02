#include <array>
#include <chrono>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db/redis_client_test_support.h"
#include "redis_test_harness.h"
#ifdef RUVIA_ENABLE_DATABASE
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_result.h"
#endif
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "worker_task_fixture.h"

namespace redis_client_test {
namespace {

std::chrono::milliseconds redis_time_ms(const ruvia::redis_value& reply) {
    const auto parts = reply.array();
    if (parts.size() != 2) {
        throw std::runtime_error("Redis TIME did not return seconds and microseconds");
    }
    return std::chrono::floor<std::chrono::milliseconds>(std::chrono::seconds(parts[0].as<std::int64_t>().value()) + std::chrono::microseconds(parts[1].as<std::int64_t>().value()));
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

template <typename entry_type, typename scan_type>
ruvia::task<void> check_live_scan(std::string_view label, std::string_view match, const std::set<entry_type>& expected, bool sparse, scan_type scan) {
    SCOPED_TRACE(label);
    constexpr std::string_view no_match = "ruvia:cursor-scan:absent:*";
    for (const auto pattern : {match, no_match}) {
        if (!sparse && pattern == no_match) {
            continue;
        }
        std::set<entry_type> entries;
        bool continued_empty = false;
        ruvia::redis_scan_options options{.match_ = pattern};
        for (int batch = 0; batch < 1024 && (batch == 0 || options.cursor_); ++batch) {
            options.count_ = 1 + batch % 2;
            const auto page = co_await scan(options);
            options.cursor_ = page.next_cursor();
            EXPECT_EQ(page.done(), !options.cursor_);
            continued_empty |= !page.done() && page.entries().empty();
            for (const auto& e : page.entries()) {
                if constexpr (std::same_as<entry_type, std::string>) {
                    entries.emplace(e);
                } else if constexpr (std::same_as<entry_type, std::pair<std::string, double>>) {
                    entries.emplace(e.value(), e.score());
                } else {
                    entries.emplace(e.key(), e.value());
                }
            }
        }
        EXPECT_FALSE(options.cursor_);
        if (pattern == no_match) {
            EXPECT_TRUE(continued_empty && entries.empty());
        } else {
            EXPECT_EQ(entries, expected);
        }
    }
}

void expect_members(const std::vector<std::string>& members, const std::set<std::string_view>& expected) {
    EXPECT_TRUE(members.size() == expected.size() && (std::set<std::string_view>{members.begin(), members.end()}) == expected);
}

void expect_stream_entries(const std::optional<std::vector<ruvia::redis_stream_read_result>>& result, std::string_view stream, std::initializer_list<std::string_view> ids) {
    ASSERT_TRUE(result && result->size() == 1U && result->front().stream() == stream);
    const auto entries = result->front().entries();
    ASSERT_EQ(entries.size(), ids.size());
    std::size_t idx = 0;
    for (const auto id : ids) {
        EXPECT_EQ(entries[idx++].id(), id);
    }
}

ruvia::task<bool> wait_for_clients_field(ruvia::redis_executor redis, ruvia::worker_ref worker, std::string_view field) {
    using namespace std::chrono_literals;
    const auto deadline = std::chrono::steady_clock::now() + 1s;
    do {
        if ((co_await redis.info("clients")).find(field) != std::string::npos) {
            co_return true;
        }
        (void)co_await ruvia::sleep_for(worker, 5ms);
    } while (std::chrono::steady_clock::now() < deadline);
    co_return false;
}

}  // namespace

// CI trimmed-config (`only-redis`) GTEST_FILTER target — preserve exact name.
TEST(Ruvia, redis_watched_empty_transaction_retires_connection_when_unwatch_is_denied) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& admin, worker_ref loop, const redis_config& config) -> task<void> {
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
                co_await expect_redis_error(
                    redis.in_watched_transaction(username, [](redis_watch_session& tx) -> task<void> {
                    EXPECT_EQ(co_await tx.ping("watched"), "watched");
                }),
                    backend_error_code::command_failed, "NOPERM");
                EXPECT_EQ(co_await control.command<std::string>("ACL", "SETUSER", username, "off"), "OK");
                co_await expect_redis_error(redis.ping(), backend_error_code::connect_failed);
                EXPECT_EQ(co_await control.command<std::string>("ACL", "SETUSER", username, "on"), "OK");
                EXPECT_EQ(co_await redis.ping("fresh"), "fresh");
            };
            co_await test::exercise_backend_client(restricted, exercise);
        } catch (...) {
            failure = std::current_exception();
        }
        EXPECT_EQ(co_await control.command<std::int64_t>("ACL", "DELUSER", username), 1);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, redis_cancel_after_exclusive_handoff_does_not_send_or_strand_next_command) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    with_live_redis_commands([](redis_client& connected) -> task<void> {
        const auto key = test::isolated_name("ruvia:handoff");
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        const auto stats_before = co_await redis.info("stats");
        // A pre-expired exclusive grant must not write or force a reconnect.
        const auto expired = redis.with_options({.timeout_ = operation_timeout(std::chrono::steady_clock::now())});
        co_await expect_redis_error(expired.pipeline().set(key, "expired").exec(), backend_error_code::timeout);
        co_await expect_redis_error(expired.multi().set(key, "expired").exec(), backend_error_code::timeout);
        EXPECT_FALSE(co_await redis.exists(key));

        for (const bool exclusive : {false, true}) {
            stop_source cancel;
            task_group commands(connected.worker());
            // The pipeline returns the only connection before its caller requests
            // stop, in the same worker turn and before the next command resumes.
            commands.spawn([](redis_executor ex, const std::string& name, stop_source& stop) -> task<void> {
                (void)co_await ex.pipeline().set(name, "committed").exec();
                stop.request_stop();
            }(redis, key, cancel));
            const auto stopped = redis.with_options({.stop_token_ = cancel.token()});
            if (exclusive) {
                commands.spawn(expect_redis_error(stopped.pipeline().set(key, "cancelled").exec(), backend_error_code::cancelled));
            } else {
                commands.spawn(expect_redis_error(stopped.set(key, "cancelled"), backend_error_code::cancelled));
            }
            commands.spawn([](redis_executor ex, const std::string& name) -> task<void> {
                EXPECT_EQ(co_await ex.get_del(name), "committed");
            }(redis, key));
            co_await commands.join();
        }
        const auto stats_after = co_await redis.info("stats");
        EXPECT_TRUE(!redis_connections_received(stats_before).empty() && redis_connections_received(stats_after) == redis_connections_received(stats_before));
    });
}

TEST(Ruvia, redis_cancel_before_shared_flush_skips_unsent_writes_and_keeps_reply_order) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& connected) -> task<void> {
        const auto key = test::isolated_name("ruvia:unsent");
        const auto redis = connected.executor();
        stop_source cancel;
        const auto stopped = redis.with_options({.stop_token_ = cancel.token()});
        task_group commands(connected.worker());
        auto read = [](redis_executor ex, const std::string& name) -> task<void> {
            EXPECT_FALSE((co_await ex.get(name)).has_value());
        };
        // All four commands join the same worker-local batch before its writer runs.
        commands.spawn(expect_redis_error(stopped.set(key, "head"), backend_error_code::cancelled));
        commands.spawn(read(redis, key));
        commands.spawn(expect_redis_error(stopped.set(key, "middle"), backend_error_code::cancelled));
        commands.spawn([](redis_executor ex) -> task<void> {
            EXPECT_EQ(co_await ex.ping("after"), "after");
        }(redis));
        cancel.request_stop();
        co_await commands.join();
        EXPECT_FALSE((co_await redis.get_del(key)).has_value());
    });
}

TEST(Ruvia, redis_shared_and_pipelined_binary_payloads_against_live_redis) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& connected) -> task<void> {
        const auto redis = connected.executor();
        constexpr std::string_view small("small\0payload", 13);
        std::string large(96 * 1024, 'x');
        large[4096] = '\0';
        const auto echo = [](redis_executor ex, std::string_view payload) -> task<void> {
            const auto reply = co_await ex.command("ECHO", payload);
            EXPECT_EQ(reply.string(), payload);
        };
        for (const bool large_first : {false, true}) {
            task_group wave(connected.worker());
            wave.spawn(echo(redis, large_first ? std::string_view(large) : small));
            wave.spawn(echo(redis, large_first ? small : std::string_view(large)));
            co_await wave.join();
            co_await echo(redis, small);
        }

        const auto key = test::isolated_name("ruvia:pipeline:single");
        for (const auto payload : {std::string_view(large), small, std::string_view(large)}) {
            const auto r = co_await redis.pipeline().command("SET", key, payload, "EX", "60").exec();
            EXPECT_TRUE(r.size() == 1U && r.front().string() == "OK");
            EXPECT_EQ(co_await redis.get(key), payload);
        }
        EXPECT_EQ(co_await redis.del(key), 1);

        const auto opt_key = test::isolated_name("ruvia:pipeline:set-options");
        const std::string first(1024, '\0'), second(1024, 'b');
        const auto res = co_await redis.pipeline().set(opt_key, "seed").set(opt_key, first).set(opt_key, second, {.previous_value_ = redis_set_previous_value_policy::return_}).set(opt_key, "skipped", {.condition_ = redis_set_condition::if_absent, .previous_value_ = redis_set_previous_value_policy::return_}).exec_each<redis_set_result>();
        EXPECT_EQ(co_await redis.get_del(opt_key), second);
        EXPECT_TRUE(res.size() == 4U && res[0].applied() && res[1].applied() && res[2].applied() && res[2].previous() == first && !res[3].applied() && res[3].previous() == second);
    });
}

#ifdef RUVIA_ENABLE_DATABASE
TEST(Ruvia, redis_query_cache_clear_prefix_observes_cold_cancellation_and_literal_keys) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& connected) -> task<void> {
        const auto redis = connected.executor();
        const auto store = make_redis_query_cache_store(redis);
        const auto base = test::isolated_name("ruvia:clear:");
        const auto prefix = base + "*:";
        const auto key = prefix + "one";
        const auto other = base + "other:one";
        EXPECT_TRUE((co_await redis.set(key, "selected")).applied());
        EXPECT_TRUE((co_await redis.set(other, "other")).applied());

        stop_source stop;
        auto pending = store->clear_prefix(prefix, {.stop_token_ = stop.token()});
        stop.request_stop();
        try {
            co_await std::move(pending);
            ADD_FAILURE() << "cancelled prefix removal completed";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::cancelled);
        }
        EXPECT_EQ(co_await redis.get(key), "selected");
        co_await store->clear_prefix(prefix);
        EXPECT_FALSE(co_await redis.get(key));
        EXPECT_EQ(co_await redis.get_del(other), "other");
    });
}

TEST(Ruvia, redis_query_cache_generation_batch_rejects_partial_advances) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& connected) -> task<void> {
        const auto redis = connected.executor();
        const auto first = test::isolated_name("ruvia:gen:first");
        const auto last = test::isolated_name("ruvia:gen:last");
        const auto store = make_redis_query_cache_store(redis);
        const std::vector<std::string> batch{first, last, last};
        EXPECT_EQ(co_await redis.hset(last, "field", "not a counter"), 1);
        try {
            (void)co_await store->get(std::nullopt, batch);
            ADD_FAILURE() << "non-string generation read as a missing counter";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::command_failed);
        }
        for (const auto invalid : {"not-a-number", "9223372036854775806"}) {
            EXPECT_TRUE((co_await redis.set(last, invalid)).applied());
            try {
                co_await store->advance_generations(batch);
                ADD_FAILURE() << "expected generation rejection";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
            }
            EXPECT_FALSE(co_await redis.get(first));
            EXPECT_EQ(co_await redis.get(last), invalid);
        }
        EXPECT_TRUE((co_await redis.set(last, "9223372036854775805")).applied());
        EXPECT_TRUE(co_await redis.expire(last, std::chrono::minutes(1)));
        const auto snapshot = co_await store->get(std::nullopt, batch);
        EXPECT_EQ(snapshot.generations_, (std::vector<std::uint64_t>{0, 9223372036854775805ULL, 9223372036854775805ULL}));
        co_await store->advance_generations(batch);
        EXPECT_EQ(co_await redis.get(first), "1");
        EXPECT_EQ(co_await redis.get(last), "9223372036854775807");
        EXPECT_EQ((co_await redis.ttl(last)).state(), redis_ttl_state::persistent);
        (void)co_await redis.del(first, last);
    });
}
#endif

TEST(Ruvia, redis_expiration_persist_and_rename_against_live_redis) {
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:exp:\0key"sv), dst = ruvia::test::isolated_name("ruvia:exp:dst"sv);
        const auto now_s = std::chrono::floor<std::chrono::seconds>(redis_time_ms(co_await redis.command("TIME")));
        const auto future = now_s + 1h, past = now_s - 1h;
        (void)co_await redis.del(key, dst);

        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), -2);
        EXPECT_FALSE(co_await redis.persist(key));
        EXPECT_FALSE(co_await redis.expire(key, 3601s));
        EXPECT_FALSE(co_await redis.pexpire(key, 7200123ms));
        EXPECT_EQ((co_await redis.ttl(key)).state(), ruvia::redis_ttl_state::missing);
        EXPECT_TRUE((co_await redis.set(key, "a\0b"sv)).applied());
        EXPECT_EQ((co_await redis.ttl(key)).state(), ruvia::redis_ttl_state::persistent);
        EXPECT_TRUE(co_await redis.expire_at(key, std::chrono::system_clock::time_point{future + 123ms + 1us}));
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), (future + 124ms).count());
        EXPECT_EQ((co_await redis.pttl(key)).state(), ruvia::redis_ttl_state::expiring);

        EXPECT_TRUE((co_await redis.set(key, "retained", {.expiration_ = ruvia::redis_set_expiration::keep_existing()})).applied());
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", key)).integer(), (future + 124ms).count());
        EXPECT_TRUE((co_await redis.set(dst, "dst")).applied());
        EXPECT_FALSE(co_await redis.rename_nx(key, dst));
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", dst)).integer(), -1);
        co_await redis.rename(key, dst);
        EXPECT_EQ((co_await redis.command("PEXPIRETIME", dst)).integer(), (future + 124ms).count());
        EXPECT_EQ(co_await redis.get(dst), "retained");
        EXPECT_FALSE(co_await redis.exists(key));

        EXPECT_TRUE(co_await redis.persist(dst));
        EXPECT_EQ((co_await redis.pttl(dst)).state(), ruvia::redis_ttl_state::persistent);
        EXPECT_FALSE(co_await redis.persist(dst));
        EXPECT_TRUE(co_await redis.expire_at(dst, std::chrono::system_clock::time_point{past}));
        EXPECT_FALSE((co_await redis.get(dst)).has_value());
        EXPECT_EQ((co_await redis.pttl(dst)).state(), ruvia::redis_ttl_state::missing);
        EXPECT_FALSE(co_await redis.expire_at(dst, std::chrono::system_clock::time_point{past}));

        EXPECT_TRUE((co_await redis.set(key, "value")).applied());
        const auto check_rel = [](ruvia::redis_transaction batch, std::string_view k, std::chrono::milliseconds dur) -> ruvia::task<void> {
            const auto [before, applied, dl, secs, ms, after] = co_await std::move(batch).command("PEXPIRETIME", k).ttl(k).pttl(k).command("TIME").exec_as<ruvia::redis_value, bool, ruvia::redis_value, ruvia::redis_ttl, ruvia::redis_ttl, ruvia::redis_value>();
            const auto s = redis_time_ms(before), e = redis_time_ms(after), exp = std::chrono::milliseconds(dl.integer());
            EXPECT_TRUE(applied && s + dur <= exp && exp <= e + dur && secs.state() == ruvia::redis_ttl_state::expiring && ms.state() == ruvia::redis_ttl_state::expiring && exp - e <= ms.remaining().value() && ms.remaining().value() <= exp - s && secs.remaining() == std::chrono::floor<std::chrono::seconds>(ms.remaining().value() + 500ms));
        };
        co_await check_rel(redis.multi().command("TIME").expire(key, 3601s), key, 3601s);
        co_await check_rel(redis.multi().command("TIME").pexpire(key, 7200123ms), key, 7200123ms);
        (void)co_await redis.del(key, dst);
    });
}

TEST(Ruvia, redis_scan_family_continues_empty_filtered_batches_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto hash = ruvia::test::isolated_name("ruvia:scan:h"sv), set = ruvia::test::isolated_name("ruvia:scan:s"sv), sorted = ruvia::test::isolated_name("ruvia:scan:z"sv);
        const auto match = ruvia::test::isolated_name("ruvia:scan:m:\0*"sv), first = ruvia::test::isolated_name("ruvia:scan:m:\0a"sv), second = ruvia::test::isolated_name("ruvia:scan:m:\0b"sv), decoy = ruvia::test::isolated_name("ruvia:scan:m:txt"sv);
        constexpr auto first_val = "value\0tail"sv;

        auto cleanup = redis.pipeline();
        (void)co_await redis.pipeline().del(hash, set, sorted).set(first, "").set(second, "").set(decoy, "").hset(hash, first, first_val, second, "", decoy, "ignored").sadd(set, first).sadd(set, second).sadd(set, decoy).zadd(sorted, -1.25, first).zadd(sorted, 2.5, second).zadd(sorted, 1, decoy).exec();
        cleanup.del(hash, set, sorted, first, second, decoy);

        const std::set<std::string> names{first, second};
        const std::set<std::pair<std::string, std::string>> fields{{first, std::string(first_val)}, {second, ""}};
        const std::set<std::pair<std::string, double>> scores{{first, -1.25}, {second, 2.5}};
        for (const bool sparse : {false, true}) {
            if (sparse) {
                auto pad = redis.pipeline();
                const auto filler = ruvia::test::isolated_name("ruvia:scan:fill"sv) + ":" + std::string(64, 'x');
                for (int i = 0; i < 64; ++i) {
                    const auto name = filler + std::to_string(i);
                    pad.set(name, "").hset(hash, name, "").sadd(set, name).zadd(sorted, 0, name);
                    cleanup.del(name);
                }
                (void)co_await std::move(pad).exec();
                co_await check_live_scan("SCAN", match, names, sparse, [&](auto opt) {
                    return redis.scan(opt);
                });
            }
            co_await check_live_scan("HSCAN", match, fields, sparse, [&](auto opt) {
                return redis.hscan(hash, opt);
            });
            co_await check_live_scan("SSCAN", match, names, sparse, [&](auto opt) {
                return redis.sscan(set, opt);
            });
            co_await check_live_scan("ZSCAN", match, scores, sparse, [&](auto opt) {
                return redis.zscan(sorted, opt);
            });
        }
        (void)co_await std::move(cleanup).exec();
    });
}

TEST(Ruvia, redis_list_and_blocking_pop_against_live_redis) {
    using namespace std::chrono_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto other = ruvia::test::isolated_name("ruvia:l:o"), queue = ruvia::test::isolated_name("ruvia:l:q"), traffic = ruvia::test::isolated_name("ruvia:l:t"), missing = ruvia::test::isolated_name("ruvia:l:m"), idx_key = ruvia::test::isolated_name(std::string_view("ruvia:l:i\0k", 11));
        constexpr std::string_view binary("a\0b", 3);
        const auto wait = ruvia::redis_block_wait::for_duration(25ms), sat = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds::max());
        (void)co_await redis.del("", other, queue, traffic, missing, idx_key);

        EXPECT_EQ(co_await redis.rpush("", binary), 1);
        EXPECT_EQ(co_await redis.lpush("", ""), 2);
        EXPECT_EQ(co_await redis.lrange("", 0, -1), (std::vector<std::string>{"", std::string(binary)}));
        EXPECT_EQ(co_await redis.lpop(""), "");
        EXPECT_EQ(co_await redis.rpop(""), binary);
        EXPECT_FALSE((co_await redis.lpop("")).has_value());
        EXPECT_EQ(co_await redis.rpush(other, "other-left"), 1);
        EXPECT_EQ(co_await redis.rpush(other, ""), 2);
        EXPECT_EQ(co_await redis.rpush("", ""), 1);
        EXPECT_EQ(co_await redis.rpush("", binary), 2);
        const std::array<std::string_view, 3> lk{missing, "", other}, rk{missing, other, ""};
        const auto l1 = co_await redis.blpop(lk, wait), r1 = co_await redis.brpop(rk, wait), l2 = co_await redis.blpop(lk, wait), r2 = co_await redis.brpop(lk, wait);
        EXPECT_TRUE(l1 && l1->key().empty() && l1->value().empty() && r1 && r1->key() == other && r1->value().empty() && l2 && l2->key().empty() && l2->value() == binary && r2 && r2->key() == other && r2->value() == "other-left");
        EXPECT_FALSE((co_await redis.blpop(lk, wait)).has_value());

        EXPECT_EQ(co_await redis.rpush(queue, binary), 1);
        const auto sl = co_await redis.with_options({.timeout_ = 3s}).blpop(queue, sat);
        EXPECT_TRUE(sl && sl->key() == queue && sl->value() == binary);

        constexpr auto min_i = (std::numeric_limits<std::int64_t>::min)(), max_i = (std::numeric_limits<std::int64_t>::max)();
        (void)co_await redis.command("RPUSH", idx_key, "head", binary, "", "n", binary, "tail");
        EXPECT_EQ(co_await redis.lrange(idx_key, min_i, max_i), (std::vector<std::string>{"head", std::string(binary), "", "n", std::string(binary), "tail"}));
        EXPECT_EQ(co_await redis.lindex(idx_key, -4), "");
        EXPECT_FALSE(co_await redis.lindex(idx_key, min_i));
        co_await redis.lset(idx_key, -1, binary);
        EXPECT_EQ(co_await redis.lrem(idx_key, -1, binary), 1);
        EXPECT_EQ((co_await redis.command("LPOS", idx_key, binary, "RANK", "-1")).integer(), 4);
        EXPECT_EQ(co_await redis.lrem(idx_key, 0, binary), 2);
        co_await redis.ltrim(idx_key, max_i, -1);
        EXPECT_TRUE((co_await redis.lrange(idx_key, 0, -1)).empty());

        constexpr std::string_view blocked = "\r\nblocked_clients:1\r\n", unblocked = "\r\nblocked_clients:0\r\n";
        ruvia::stop_source cancel;
        ruvia::task_group cancelling(connected.worker());
        cancelling.spawn([](ruvia::redis_executor ex, std::string q, ruvia::stop_token tok) -> ruvia::task<void> {
            co_await expect_redis_error(ex.with_options({.timeout_ = 3s, .stop_token_ = std::move(tok)}).blpop(q, ruvia::redis_block_wait::indefinitely()), ruvia::backend_error_code::cancelled);
        }(redis, queue, cancel.token()));
        cancelling.spawn([](ruvia::redis_executor ex, ruvia::worker_ref w, std::string t, ruvia::stop_source& src, std::string_view field) -> ruvia::task<void> {
            EXPECT_TRUE(co_await wait_for_clients_field(ex, w, field));
            for (int i = 0; i < 8; ++i) {
                const auto v = std::to_string(i);
                EXPECT_EQ(co_await ex.rpush(t, v), 1);
                EXPECT_EQ(co_await ex.lpop(t), v);
            }
            src.request_stop();
        }(redis, connected.worker(), traffic, cancel, blocked));
        co_await cancelling.join();
        EXPECT_TRUE(co_await wait_for_clients_field(redis, connected.worker(), unblocked));

        ruvia::task_group waking(connected.worker());
        waking.spawn([](ruvia::redis_executor ex, std::string q, std::string_view bin) -> ruvia::task<void> {
            const auto v = co_await ex.with_options({.timeout_ = 3s}).brpop(q, ruvia::redis_block_wait::indefinitely());
            EXPECT_TRUE(v && v->key() == q && v->value() == bin);
        }(redis, queue, binary));
        waking.spawn([](ruvia::redis_executor ex, ruvia::worker_ref w, std::string q, std::string_view bin, std::string_view field) -> ruvia::task<void> {
            EXPECT_TRUE(co_await wait_for_clients_field(ex, w, field));
            EXPECT_EQ(co_await ex.lpush(q, bin), 1);
        }(redis, connected.worker(), queue, binary, blocked));
        co_await waking.join();
        EXPECT_FALSE((co_await redis.rpop(queue)).has_value());
    });
}

TEST(Ruvia, redis_set_and_sorted_set_commands_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto left = ruvia::test::isolated_name("ruvia:s:\0l"sv), right = ruvia::test::isolated_name("ruvia:s:r"sv), drained = ruvia::test::isolated_name("ruvia:s:d"sv), zkey = ruvia::test::isolated_name("ruvia:z:b"sv);
        constexpr auto binary = "a\0"sv, high = "a\x80"sv;
        (void)co_await redis.del(left, right, drained, zkey);

        EXPECT_EQ((co_await redis.command("SADD", left, "", binary, "a")).integer(), 3);
        EXPECT_EQ((co_await redis.command("SADD", right, "", binary, high)).integer(), 3);
        EXPECT_EQ(co_await redis.sadd(drained, ""), 1);
        EXPECT_EQ(co_await redis.srand_member(drained), "");
        EXPECT_EQ(co_await redis.spop(drained), "");
        EXPECT_FALSE(co_await redis.exists(drained));
        expect_members(co_await redis.sinter(left, right, left), {"", binary});
        expect_members(co_await redis.sunion(std::array<std::string_view, 3>{drained, left, right}), {"", binary, "a", high});
        expect_members(co_await redis.sdiff(left, right), {"a"});
        expect_members(co_await redis.sdiff(right, left), {high});
        EXPECT_EQ((co_await redis.command("SINTERSTORE", right, left, right)).integer(), 2);
        expect_members(co_await redis.smembers(right), {"", binary});
        EXPECT_EQ((co_await redis.command("SDIFFSTORE", left, left, left)).integer(), 0);
        EXPECT_FALSE(co_await redis.exists(left));
        const auto [present, absent, removed, after] = co_await redis.multi().sis_member(right, binary).sis_member(right, "a").srem(right, binary).sis_member(right, binary).exec_as<bool, bool, std::int64_t, bool>();
        EXPECT_TRUE(present && !absent && removed == 1 && !after);

        constexpr auto inf = std::numeric_limits<double>::infinity(), max_f = (std::numeric_limits<double>::max)(), min_sub = std::numeric_limits<double>::denorm_min(), iedge = 0x1p53;
        constexpr std::array<std::pair<std::string_view, double>, 12> expected{{{"first", -inf}, {"smallest", -max_f}, {"neg-sub", -min_sub}, {"", 0}, {"a", 0}, {binary, 0}, {"\x80"sv, 0}, {"pos-sub", min_sub}, {"edge", iedge}, {"next", iedge + 2}, {"largest", max_f}, {"last", inf}}};
        for (auto it = expected.rbegin(); it != expected.rend(); ++it) {
            EXPECT_EQ(co_await redis.zadd(zkey, it->second, it->first), 1);
            EXPECT_EQ(co_await redis.zscore(zkey, it->first), std::optional<double>(it->second));
        }
        const auto ranked = co_await redis.zrange_with_scores(zkey, 0, -1);
        EXPECT_EQ(ranked.size(), expected.size());
        for (std::size_t i = 0; i < ranked.size() && i < expected.size(); ++i) {
            EXPECT_TRUE(ranked[i].value() == expected[i].first && ranked[i].score() == expected[i].second);
        }
        EXPECT_EQ(co_await redis.zrange(zkey, 3, -6), (std::vector<std::string>{"", "a", std::string(binary), "\x80"}));
        EXPECT_EQ(co_await redis.zcount(zkey, -inf, inf), 12);
        EXPECT_EQ(co_await redis.zcount(zkey, -max_f, max_f), 10);
        EXPECT_EQ(co_await redis.zcount(zkey, 0, 0), 4);
        EXPECT_EQ(co_await redis.zcount(zkey, iedge, iedge + 2), 2);
        EXPECT_EQ(co_await redis.zcount(zkey, iedge + 2, iedge), 0);
        (void)co_await redis.del(left, right, zkey);
    });
}

TEST(Ruvia, redis_stream_read_and_group_lifecycle_against_live_redis) {
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto stream = ruvia::test::isolated_name("ruvia:stream:grp"sv);
        constexpr auto group = "readers"sv, consumer = "alice"sv, field = "field\0\r\n\xff"sv, value = "value\0\r\n\xff"sv;
        const auto redis = connected.executor().with_options({.timeout_ = 3s});
        (void)co_await redis.del(stream);
        const auto add1 = co_await redis.command("XADD", stream, "1-0", "", "", field, value);
        EXPECT_EQ(add1.string(), "1-0");
        (void)co_await redis.command("XADD", stream, "2-0", "body", "to-delete");
        (void)co_await redis.command("XADD", stream, "3-0", "body", "no-ack");
        const auto mk = co_await redis.command("XGROUP", "CREATE", stream, group, "0-0");
        EXPECT_EQ(mk.string(), "OK");

        const auto sat = ruvia::redis_block_wait::for_duration(std::chrono::milliseconds::max());
        const std::array from_start{ruvia::redis_stream_read_view{.stream_ = stream, .id_ = "0-0"}}, undelivered{ruvia::redis_stream_read_view{.stream_ = stream, .id_ = ">"}}, after_first{ruvia::redis_stream_read_view{.stream_ = stream, .id_ = "1-0"}};
        const ruvia::redis_xread_group_options no_ack{.acknowledgement_ = ruvia::redis_xread_group_acknowledgement_policy::no_ack};

        expect_stream_entries(co_await redis.xread(from_start, {.count_ = 1, .block_ = sat}), stream, {"1-0"});
        const auto first = co_await redis.xread_group(group, consumer, undelivered, {.count_ = 1, .block_ = sat});
        expect_stream_entries(first, stream, {"1-0"});
        if (first && !first->empty() && !first->front().entries().empty()) {
            const auto f = first->front().entries().front().fields();
            EXPECT_TRUE(f.size() == 2U && f[0].key().empty() && f[0].value().empty() && f[1].key() == field && f[1].value() == value);
        }
        expect_stream_entries(co_await redis.xread_group(group, "bob", from_start), stream, {});
        expect_stream_entries(co_await redis.xread_group(group, consumer, undelivered, {.count_ = 1}), stream, {"2-0"});
        EXPECT_EQ((co_await redis.command("XDEL", stream, "2-0")).integer(), 1);
        const auto del_e = co_await redis.xread_group(group, consumer, after_first, no_ack);
        expect_stream_entries(del_e, stream, {"2-0"});
        if (del_e && !del_e->empty() && !del_e->front().entries().empty()) {
            EXPECT_TRUE(del_e->front().entries().front().fields().empty());
        }
        expect_stream_entries(co_await redis.xread_group(group, consumer, undelivered, no_ack), stream, {"3-0"});
        EXPECT_FALSE((co_await redis.xread_group(group, consumer, undelivered)).has_value());
        EXPECT_EQ((co_await redis.command("XACK", stream, group, "1-0", "2-0", "3-0", "4-0")).integer(), 2);
        EXPECT_EQ((co_await redis.command("XACK", stream, group, "1-0", "2-0")).integer(), 0);
        expect_stream_entries(co_await redis.xread_group(group, consumer, from_start), stream, {});
        EXPECT_EQ(co_await redis.del(stream), 1);
    });
}

TEST(Ruvia, redis_mget_and_hash_commands_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        using hash_field = std::pair<std::string_view, std::string_view>;
        using opt_str = std::optional<std::string>;
        using opt_vec = std::vector<opt_str>;
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:mg:\0b"sv), hash = ruvia::test::isolated_name("ruvia:h:k"sv), empty_k = ruvia::test::isolated_name("ruvia:mg:e"sv), missing = ruvia::test::isolated_name("ruvia:mg:m"sv);
        constexpr auto field = "field\0\r\n\xff"sv, payload = "val\0\r\n\xff"sv;
        (void)co_await redis.del(key, hash, empty_k, missing);

        EXPECT_THROW((void)redis.hset(hash, std::span<const hash_field>{}), std::invalid_argument);
        EXPECT_THROW((void)redis.hmget(hash, std::span<const std::string_view>{}), std::invalid_argument);
        EXPECT_TRUE((co_await redis.set(key, payload)).applied());
        EXPECT_TRUE((co_await redis.set(empty_k, "")).applied());

        auto ins_h = [&] {
            std::string f(field), v(payload);
            const std::array<hash_field, 2> fs{{{f, v}, {{}, {}}}};
            auto p = redis.hset(hash, fs);
            f.front() = 'x';
            v.front() = 'x';
            return p;
        };
        EXPECT_EQ(co_await ins_h(), 2);
        auto mg = [&] {
            std::string k(key);
            const std::array<std::string_view, 5> ks{hash, k, missing, empty_k, k};
            auto p = redis.mget(std::span<const std::string_view>(ks));
            k.back() = 'x';
            return p;
        };
        EXPECT_EQ(co_await mg(), (opt_vec{std::nullopt, std::string(payload), std::nullopt, "", std::string(payload)}));
        auto hmg = [&] {
            std::string f(field);
            const std::array<std::string_view, 4> fs{f, "missing", {}, f};
            auto p = redis.hmget(hash, fs);
            f.front() = 'x';
            return p;
        };
        EXPECT_EQ(co_await hmg(), (opt_vec{std::string(payload), std::nullopt, "", std::string(payload)}));
        const auto all = co_await redis.hget_all(hash);
        std::set<std::pair<std::string_view, std::string_view>> pairs;
        for (const auto& e : all) {
            pairs.emplace(e.key(), e.value());
        }
        EXPECT_EQ(pairs, (std::set<std::pair<std::string_view, std::string_view>>{{"", ""}, {field, payload}}));

        const auto [added, vals, he, hm, len] = co_await redis.pipeline().hset(hash, "wide", "9223372036854775808", "frac", "-12.5", "bad", "42\0x"sv).hmget(hash, "", "missing", "frac").hexists(hash, "").hexists(hash, "missing").hlen(hash).exec_as<std::int64_t, opt_vec, bool, bool, std::int64_t>();
        EXPECT_TRUE(added == 3 && he && !hm && len == 5 && vals == (opt_vec{"", std::nullopt, "-12.5"}));

        const auto [wide, frac, trailing, miss_v, empty_v] = co_await redis.multi().hget(hash, "wide").hget(hash, "frac").hget(hash, "bad").hget(hash, "missing").hget(hash, "").exec_as<ruvia::redis_value, ruvia::redis_value, ruvia::redis_value, ruvia::redis_value, ruvia::redis_value>();
        EXPECT_TRUE(wide.as<std::uint64_t>() == (std::uint64_t{1} << 63) && frac.as<double>() == -12.5 && !miss_v.as<std::int64_t>());
        EXPECT_THROW((void)wide.as<std::int64_t>(), ruvia::conversion_error);
        EXPECT_THROW((void)trailing.as<std::int64_t>(), ruvia::conversion_error);
        EXPECT_THROW((void)empty_v.as<std::int64_t>(), ruvia::conversion_error);

        constexpr auto min_i = (std::numeric_limits<std::int64_t>::min)(), max_i = (std::numeric_limits<std::int64_t>::max)();
        EXPECT_EQ(co_await redis.hdel(hash, field), 1);
        EXPECT_EQ(co_await redis.hincr_by(hash, field, min_i), min_i);
        EXPECT_EQ(co_await redis.hincr_by(hash, field, max_i), -1);
        const auto [rem_n, after_del, dec, sdec] = co_await redis.multi().hdel(hash, field).hget(hash, field).hincr_by(hash, field, -9).command("HINCRBYFLOAT", hash, field, "0.75").exec_as<std::int64_t, opt_str, std::int64_t, ruvia::redis_value>();
        EXPECT_TRUE(rem_n == 1 && !after_del && dec == -9 && sdec.as<double>() == -8.25);
        EXPECT_EQ(co_await redis.del(key, hash, empty_k), 3);
    });
}

TEST(Ruvia, redis_eval_wrong_type_and_direct_pair_decoding_against_live_redis) {
    with_live_redis_commands([](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto key = ruvia::test::isolated_name("ruvia:wrongtype");
        EXPECT_EQ(co_await redis.hset(key, "field", "preserved"), 1);

        const std::array keys{std::string_view(key)};
        const std::array streams{ruvia::redis_stream_read_view{.stream_ = key, .id_ = "0-0"}};
        co_await expect_redis_error(redis.get(key), ruvia::backend_error_code::command_failed, "WRONGTYPE");
        co_await expect_redis_error(redis.set(key, "x", {.previous_value_ = ruvia::redis_set_previous_value_policy::return_}), ruvia::backend_error_code::command_failed, "WRONGTYPE");
        co_await expect_redis_error(redis.zscore(key, "m"), ruvia::backend_error_code::command_failed, "WRONGTYPE");
        co_await expect_redis_error(redis.blpop(keys, ruvia::redis_block_wait::for_duration(std::chrono::milliseconds(50))), ruvia::backend_error_code::command_failed, "WRONGTYPE");
        co_await expect_redis_error(redis.xread(streams), ruvia::backend_error_code::command_failed, "WRONGTYPE");
        EXPECT_EQ(co_await redis.hget(key, "field"), "preserved");
        EXPECT_EQ(co_await redis.del(key), 1);

        constexpr std::string_view err_script = "return redis.error_reply('ERR invalid script input')", missing_sha = "0000000000000000000000000000000000000000";
        const auto check_err = [](const ruvia::redis_value& v, std::string_view pfx) {
            EXPECT_TRUE(v.is_error() && v.error().starts_with(pfx));
        };
        check_err(co_await redis.eval(err_script), "ERR invalid script input");
        check_err(co_await redis.eval_sha(missing_sha), "NOSCRIPT ");
        const auto [p_err, p_ok] = co_await redis.pipeline().eval(err_script).ping("pipe").exec_as<ruvia::redis_value, std::string>();
        check_err(p_err, "ERR invalid script input");
        EXPECT_EQ(p_ok, "pipe");
        const auto [t_err, t_ok] = co_await redis.multi().eval_sha(missing_sha).ping("tx").exec_as<ruvia::redis_value, std::string>();
        check_err(t_err, "NOSCRIPT ");
        EXPECT_EQ(t_ok, "tx");

        const ruvia::redis_script nested_error("redis.call('INCR', KEYS[1]); return {redis.error_reply('NOSCRIPT script result')}");
        const auto first = co_await redis.eval_script(nested_error, keys);
        EXPECT_TRUE(first.is_array() && first.array().size() == 1U && first.array()[0].is_error());
        co_await expect_redis_error(redis.eval_script<std::vector<std::string>>(nested_error, keys), ruvia::backend_error_code::command_failed, "NOSCRIPT");
        EXPECT_EQ(co_await redis.get(key), "2");
        EXPECT_EQ(co_await redis.del(key), 1);

        const ruvia::redis_script diagnostic("redis.call('INCR', KEYS[1]); return redis.error_reply('redis transaction reply 2: NOSCRIPT script result')");
        check_err(co_await redis.eval_script(diagnostic, keys), "redis transaction reply 2:");
        co_await expect_redis_error(redis.eval_script<std::int64_t>(diagnostic, keys), ruvia::backend_error_code::command_failed, "NOSCRIPT");
        EXPECT_EQ(co_await redis.get(key), "2");
        EXPECT_EQ(co_await redis.del(key), 1);

        using pairs = std::vector<std::pair<std::string, std::optional<bool>>>;
        const pairs expected{{"missing", std::nullopt}, {"off", false}, {"on", true}};
        EXPECT_EQ((co_await redis.command<pairs>("EVAL", "return {'missing',false,'off',0,'on',1}", "0")), expected);
        EXPECT_EQ((co_await redis.command<pairs>("EVAL", "return {{'missing',false},{'off',0},{'on',1}}", "0")), expected);
        EXPECT_FALSE((co_await redis.command<std::optional<pairs>>("EVAL", "return false", "0")).has_value());
        for (const auto bad : {"return {'x',1,'y'}", "return {{'x',1},'y',0}", "return {'x',1,{'y',0},0}"}) {
            co_await expect_redis_error(redis.command<pairs>("EVAL", bad, "0"), ruvia::backend_error_code::protocol_error);
        }
        co_await expect_conversion_error(redis.command<pairs>("EVAL", "return {{'bad',2},{'later',1}}", "0"), ruvia::conversion_error::code_type::invalid_format);
        const auto scored = co_await redis.command<ruvia::redis_scored_value>("EVAL", "return {'member','-inf'}", "0");
        EXPECT_TRUE(scored.value() == "member" && scored.score() == -std::numeric_limits<double>::infinity());
    });
}

TEST(Ruvia, redis_watched_cold_commands_cannot_write_after_exec_or_discard) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& connected) -> task<void> {
        const auto redis = connected.executor();
        const auto key = test::isolated_name("ruvia:watch:cold");
        const auto committed = co_await redis.in_watched_transaction(key, [&key](redis_watch_session& tx) -> task<void> {
            auto late = tx.set(key, "late");
            tx.queue().set(key, "committed");
            EXPECT_TRUE((co_await tx.exec()).has_value());
            EXPECT_THROW((void)co_await std::move(late), std::logic_error);
        });
        EXPECT_TRUE(committed);
        const auto discarded = co_await redis.in_watched_transaction(key, [&key](redis_watch_session& tx) -> task<void> {
            auto late = tx.command<std::int64_t>("DEL", key);
            co_await tx.discard();
            EXPECT_THROW((void)co_await std::move(late), std::logic_error);
        });
        EXPECT_FALSE(discarded);
        EXPECT_EQ(co_await redis.get_del(key), "committed");
    });
}

TEST(Ruvia, redis_transaction_nested_replies_queue_drain_and_watch_reuse_against_live_redis) {
    using namespace std::string_view_literals;
    with_live_redis_commands([](ruvia::redis_client& connected, ruvia::redis_client& connected_peer) -> ruvia::task<void> {
        using opt_str = std::optional<std::string>;
        const auto redis = connected.executor(), peer = connected_peer.executor();
        const auto stream = ruvia::test::isolated_name("ruvia:tx:s"sv), key = ruvia::test::isolated_name("ruvia:tx:k"sv), marker = ruvia::test::isolated_name("ruvia:tx:m"sv), missing = ruvia::test::isolated_name("ruvia:tx:x"sv);
        (void)co_await redis.del(stream, key, marker, missing);
        const auto stats_before = co_await peer.info("stats");

        const auto replies = co_await redis.multi().command("XADD", stream, "1-0", "note\0raw"sv, "", "ratio", "-1.25").command("XREAD", "STREAMS", stream, "0-0").command("XREAD", "STREAMS", stream, "1-0").get(missing).hget_all(missing).get(stream).exists(missing).exists(stream).command("EXISTS", stream, stream).command("TTL", missing).exec();
        EXPECT_EQ(co_await redis.del(stream), 1);
        [&] {
            ASSERT_EQ(replies.size(), 10U);
            const auto streams = replies[1].array();
            ASSERT_EQ(streams.size(), 1U);
            const auto stream_reply = streams.front().array();
            ASSERT_EQ(stream_reply.size(), 2U);
            const auto entries = stream_reply[1].array();
            ASSERT_EQ(entries.size(), 1U);
            const auto entry = entries.front().array();
            ASSERT_EQ(entry.size(), 2U);
            const auto fields = entry[1].array();
            EXPECT_TRUE(replies[0].as<std::string_view>() == "1-0"sv && fields.size() == 4U && fields[0].as<std::string_view>() == "note\0raw"sv && fields[3].as<double>() == -1.25);
            EXPECT_TRUE(replies[2].is_null() && !replies[3].as<std::string_view>() && replies[4].array().empty() && replies[5].is_error() && replies[5].error().starts_with("WRONGTYPE ") && replies[6].as<bool>() == false && replies[7].as<bool>() == true && replies[9].as<std::int16_t>() == -2);
            EXPECT_THROW((void)replies[4].as<std::string_view>(), ruvia::conversion_error);
            EXPECT_THROW((void)replies[8].as<bool>(), ruvia::conversion_error);
            EXPECT_THROW((void)replies[9].as<std::uint16_t>(), ruvia::conversion_error);
        }();

        co_await expect_redis_error(redis.multi().set(key, "uncommitted").command("GET").command("SET").get(key).exec(), ruvia::backend_error_code::command_failed, "reply 1:");
        const auto committed = co_await redis.in_watched_transaction(key, [&key](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
            EXPECT_EQ(co_await tx.get(key), std::nullopt);
            auto& q = tx.queue();
            q.set(key, std::string(64 * 1024, 'x'));
            EXPECT_THROW(q.command("MULTI"), std::invalid_argument);
            q.command("APPEND", key, "\0end"sv);
            EXPECT_EQ(q.size(), 2U);
        });
        EXPECT_TRUE(committed);
        EXPECT_EQ(co_await redis.get_del(key), std::string(64 * 1024, 'x') + std::string("\0end"sv));

        const auto conflicted = co_await redis.in_watched_transaction(key, [&key, &peer](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
            tx.queue().set(key, "stale");
            EXPECT_TRUE((co_await peer.set(key, "peer")).applied());
            EXPECT_FALSE((co_await tx.exec_each<ruvia::redis_value>()).has_value());
        });
        EXPECT_FALSE(conflicted);
        const auto [skipped, cur, miss_v, stored, empty_v] = co_await redis.multi().set(key, "stale", {.condition_ = ruvia::redis_set_condition::if_absent}).get(key).get(marker).set(marker, "").get(marker).exec_as<ruvia::redis_set_result, opt_str, opt_str, ruvia::redis_set_result, opt_str>();
        EXPECT_TRUE(!skipped.applied() && cur == "peer" && !miss_v && stored.applied() && empty_v == "");
        EXPECT_TRUE((co_await peer.set(key, "next")).applied());
        EXPECT_EQ((co_await redis.multi().get(key).get(marker).exec_each<opt_str>()), (std::vector<opt_str>{"next", ""}));
        EXPECT_EQ(co_await redis.del(key, marker), 2);
        const auto stats_after = co_await peer.info("stats");
        EXPECT_TRUE(!redis_connections_received(stats_before).empty() && redis_connections_received(stats_after) == redis_connections_received(stats_before));
    });
}

}  // namespace redis_client_test
