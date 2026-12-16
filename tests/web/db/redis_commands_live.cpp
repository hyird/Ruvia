#include <array>
#include <chrono>
#include <cmath>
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

#include "redis_test_harness.h"
#include "ruvia/redis_executor.h"
#include "ruvia/task_group.h"
#include "web/db/redis_client_test_support.h"
#include "worker_task_fixture.h"

namespace redis_client_test {

TEST(Ruvia, redis_watched_empty_transaction_retires_connection_when_unwatch_is_denied) {
    using namespace ruvia;
    with_live_redis_commands([](redis_client& admin, event_loop_ref loop, const redis_config& config) -> task<void> {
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
                    (void)co_await redis.in_watched_transaction(username, [](redis_watch_session& tx) -> task<void> {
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
            ruvia::task_group wave(connected.worker());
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
        ruvia::task_group cancelling(connected.worker());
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

        ruvia::task_group waking(connected.worker());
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

        const auto committed = co_await redis.in_watched_transaction(key, [&key](redis_watch_session& tx) -> task<void> {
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

}  // namespace redis_client_test
