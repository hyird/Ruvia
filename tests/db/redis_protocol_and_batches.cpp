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

#include "db/redis_client_test_support.h"
#include "db/redis_peer.h"
#include "redis_test_harness.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace redis_client_test {
namespace {

template <typename s>
concept const_redis_commands = requires(const s& r, std::span<const std::string_view> ks, std::span<const ruvia::redis_stream_read_view> ss) {
    r.ping();
    r.info();
    r.info("memory");
    r.set("k", "v");
    r.mget("a", "b");
    r.mget(ks);
    r.hset("h", "a", "1", "b", "2");
    r.hmget("h", "a", "b");
    r.command("GET", "k");
    r.blpop(ks, ruvia::redis_block_wait::indefinitely());
    r.brpop("k", ruvia::redis_block_wait::indefinitely());
    r.xread(ss);
    r.xread_group("g", "c", ss);
};

template <typename b>
concept redis_batch_value_categories = requires(b& l, b&& r) {
    { l.set("k", "v").mget("k").command("PING") } -> std::same_as<b&>;
    { std::move(r).set("k", "v").mget("k").command("PING") } -> std::same_as<b&&>;
    { std::move(r).set("k", "v").exec() } -> std::same_as<ruvia::task<std::vector<ruvia::redis_value>>>;
};

template <typename t>
concept can_const_set = requires(const t& b) { b.set("k", "v"); };
template <typename t>
concept can_move_string = requires(t v) { std::move(v).string(); };
template <typename t>
concept can_move_error = requires(t v) { std::move(v).error(); };
template <typename t>
concept can_move_array = requires(t v) { std::move(v).array(); };
template <typename t>
concept accepts_argument_list_blocking = requires(const t& ex, ruvia::redis_block_wait w) { ex.blpop({"a", "b"}, w); } && requires(const t& ex, ruvia::redis_block_wait w) { ex.brpop({"a", "b"}, w); } && requires(const t& ex) { ex.xread({ruvia::redis_stream_read_view{"s", "0"}}); } && requires(const t& ex) { ex.xread_group("g", "c", {ruvia::redis_stream_read_view{"s", ">"}}); };

static_assert(const_redis_commands<ruvia::redis_executor> && !const_redis_commands<ruvia::redis_pipeline> && !const_redis_commands<ruvia::redis_transaction>);
static_assert(redis_batch_value_categories<ruvia::redis_pipeline> && redis_batch_value_categories<ruvia::redis_transaction>);
static_assert(!can_const_set<ruvia::redis_pipeline> && !can_const_set<ruvia::redis_transaction>);
static_assert(!can_move_string<ruvia::redis_value> && !can_move_error<ruvia::redis_value> && !can_move_array<ruvia::redis_value>);
static_assert(requires(ruvia::redis_value v) { std::move(v).take_string(); std::move(v).take_error(); std::move(v).take_array(); });
static_assert(requires(ruvia::redis_set_result r, ruvia::redis_key_value kv, ruvia::redis_scored_value sv, ruvia::redis_scan_result p, ruvia::redis_stream_entry e, ruvia::redis_stream_read_result sr) { std::move(r).take_previous(); std::move(kv).take_key(); std::move(kv).take_value(); std::move(sv).take_value(); std::move(p).take_entries(); std::move(e).take_id(); std::move(e).take_fields(); std::move(sr).take_stream(); std::move(sr).take_entries(); });
static_assert(accepts_argument_list_blocking<ruvia::redis_executor>);
static_assert(!std::is_copy_constructible_v<ruvia::redis_scan_result> && !std::is_copy_assignable_v<ruvia::redis_scan_result> && !std::is_copy_constructible_v<ruvia::redis_hscan_result> && !std::is_copy_assignable_v<ruvia::redis_hscan_result> && !std::is_copy_constructible_v<ruvia::redis_zscan_result> && !std::is_copy_assignable_v<ruvia::redis_zscan_result>);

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
static_assert(!ruvia::redis_watched_callback<non_movable_watched_cb> && ruvia::redis_watched_callback<move_only_watched_cb>);

using ruvia::test::redis_bulk_reply;

std::string resp_array(std::initializer_list<std::string_view> items) {
    std::string out = "*" + std::to_string(items.size()) + "\r\n";
    for (const auto item : items) {
        out.append(item);
    }
    return out;
}

void append_tx_replies(std::vector<std::string>& wire, std::span<const std::string_view> replies) {
    wire.emplace_back("+OK\r\n");
    wire.insert(wire.end(), replies.size(), "+QUEUED\r\n");
    auto& exec = wire.emplace_back("*" + std::to_string(replies.size()) + "\r\n");
    for (const auto r : replies) {
        exec.append(r);
    }
}

void expect_batch_commands(const std::vector<std::vector<std::string>>& cmds, const std::vector<std::vector<std::string>>& expected, std::size_t before_multi) {
    ASSERT_EQ(cmds.size(), (before_multi + 1) * expected.size() + 2);
    std::size_t idx = 0;
    for (std::size_t b = 0; b <= before_multi; ++b) {
        if (b == before_multi) {
            EXPECT_EQ(cmds[idx++], (std::vector<std::string>{"MULTI"}));
        }
        for (const auto& cmd : expected) {
            EXPECT_EQ(cmds[idx++], cmd);
        }
    }
    EXPECT_EQ(cmds[idx], (std::vector<std::string>{"EXEC"}));
}

template <typename result_type, typename check_type>
void check_moves(const result_type& original, const result_type& seed, check_type check) {
    auto input = original, dst = seed;
    dst = std::move(input);
    check(dst);
    const result_type moved(std::move(dst));
    check(moved);
}

}  // namespace

TEST(Ruvia, redis_value_options_and_pre_io_validation) {
    using namespace std::chrono_literals;
    const auto sat = ruvia::redis_block_wait::for_duration(std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()});
    EXPECT_TRUE(!sat.infinite() && sat.duration() == (std::chrono::milliseconds::max)() && ruvia::redis_block_wait::for_duration(std::chrono::duration<std::uint64_t>{(std::numeric_limits<std::uint64_t>::max)()}).duration() == (std::chrono::milliseconds::max)() && ruvia::redis_block_wait::for_duration(1ns).duration() == 1ms && ruvia::redis_block_wait::for_duration(1001us).duration() == 2ms && ruvia::redis_block_wait::for_duration(2s).duration() == 2000ms);
    EXPECT_THROW((void)ruvia::redis_block_wait::for_duration(0ms), std::invalid_argument);
    EXPECT_THROW((void)ruvia::redis_block_wait::for_duration(-1ns), std::invalid_argument);
    EXPECT_THROW((void)ruvia::redis_block_wait::for_duration(-1ms), std::invalid_argument);
    const auto inf = ruvia::redis_block_wait::indefinitely();
    EXPECT_TRUE(inf.infinite() && !inf.duration());

    const auto exp = ruvia::redis_set_expiration::expires_after(1500ms), keep = ruvia::redis_set_expiration::keep_existing();
    EXPECT_TRUE(exp.duration() == 1500ms && !exp.keeps_existing() && !keep.duration() && keep.keeps_existing());
    EXPECT_THROW((void)ruvia::redis_set_expiration::expires_after(0ms), std::invalid_argument);
    EXPECT_THROW((void)ruvia::redis_set_expiration::expires_after(-1ms), std::invalid_argument);

    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    ruvia::test::with_connected_redis_client(worker, {}, [](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto r = client.executor();
        const std::span<const std::string_view> empty;
        EXPECT_THROW((void)r.expire("key", 0s), std::invalid_argument);
        EXPECT_THROW((void)r.expire("key", -1s), std::invalid_argument);
        EXPECT_THROW((void)r.mget(empty), std::invalid_argument);
        EXPECT_THROW((void)r.sinter(empty), std::invalid_argument);
        EXPECT_THROW((void)r.sunion(empty), std::invalid_argument);
        EXPECT_THROW((void)r.sdiff(empty), std::invalid_argument);
        co_return;
    });
}

TEST(Ruvia, redis_batch_builders_ownership_reuse_and_command_guards) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    ruvia::test::with_connected_redis_client(worker, {}, [](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto ex = client.executor();
        const auto check_reuse = [](auto batch) {
            batch.set(std::string(128, 'k'), std::string(128, 'v'));
            std::optional moved(std::move(batch));
            EXPECT_TRUE(batch.empty());
            EXPECT_EQ(moved->size(), 1U);
            EXPECT_THROW(batch.get("moved"), std::logic_error);
            auto cold = std::move(*moved).exec();
            EXPECT_TRUE(moved->empty());
            (void)cold;
            EXPECT_THROW(moved->incr_by("used", 1), std::logic_error);
            EXPECT_THROW((void)std::move(*moved).exec(), std::logic_error);
        };
        check_reuse(ex.pipeline());
        check_reuse(ex.multi());

        auto pipe = ex.pipeline();
        auto tx = ex.multi();
        for (const auto& args : std::array<std::vector<std::string_view>, 4>{{{"wAtCh", "key"}, {"uNwAtCh"}, {"MULTI"}, {"EXEC"}}}) {
            const std::span<const std::string_view> cmd(args);
            EXPECT_THROW((void)ex.command(cmd), std::invalid_argument);
            EXPECT_THROW(pipe.command(cmd), std::invalid_argument);
            EXPECT_THROW(tx.command(cmd), std::invalid_argument);
        }
        for (const auto word : {"SYNC", "PSYNC", "REPLCONF", "BLPOP", "UNSUBSCRIBE", "PUNSUBSCRIBE", "SUNSUBSCRIBE"}) {
            EXPECT_THROW(pipe.command(word, "key"), std::invalid_argument);
            EXPECT_THROW(tx.command(word, "key"), std::invalid_argument);
        }
        pipe.zadd("key", std::numeric_limits<double>::infinity(), "m");
        tx.zadd("key", -std::numeric_limits<double>::infinity(), "m");
        EXPECT_THROW(pipe.zadd("key", std::numeric_limits<double>::quiet_NaN(), "m"), std::invalid_argument);
        EXPECT_THROW(tx.zadd("key", std::numeric_limits<double>::quiet_NaN(), "m"), std::invalid_argument);
        co_return;
    });
}

TEST(Ruvia, redis_batches_wire_encoding_and_rejected_multi) {
    const std::string srep = "*1\r\n*2\r\n$6\r\nstream\r\n*1\r\n*2\r\n$3\r\n1-0\r\n*2\r\n$5\r\nfield\r\n$5\r\nvalue\r\n";
    (void)with_scripted_redis({srep, srep, "+PONG\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto check = [](const ruvia::redis_value& v) {
            EXPECT_TRUE(v.array()[0].array()[0].string() == "stream" && v.array()[0].array()[1].array()[0].array()[1].array()[1].string() == "value");
        };
        check(co_await redis.command("XREAD", "MAXCOUNT", "1", "MAXSIZE", "100", "STREAMS", "stream", "0"));
        const auto p = co_await redis.pipeline().command("XREADGROUP", "MAXCOUNT", "1", "GROUP", "BLOCK", "STREAMS", "MAXSIZE", "100", "STREAMS", "stream", "0").ping().exec();
        EXPECT_TRUE(p.size() == 2U && p[1].string() == "PONG");
        check(p[0]);
    });

    const auto rejected_cmds = with_scripted_redis({"-NOPERM MULTI is not permitted\r\n", "+OK\r\n", "-ERR EXEC without MULTI\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        co_await expect_redis_error(connected.executor().multi().set("key", "value").exec(), ruvia::backend_error_code::command_failed, "NOPERM MULTI");
    });
    EXPECT_EQ(rejected_cmds, (std::vector<std::vector<std::string>>{{"MULTI"}}));

    const auto malformed_multi = with_scripted_redis({"$2\r\nOK\r\n", "+QUEUED\r\n", "*1\r\n+OK\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        co_await expect_redis_error(connected.executor().multi().set("key", "value").exec(), ruvia::backend_error_code::protocol_error);
    });
    EXPECT_EQ(malformed_multi, (std::vector<std::vector<std::string>>{{"MULTI"}}));

    constexpr std::array<std::string_view, 5> arg_r{":1\r\n", ":2\r\n", "*1\r\n$5\r\nentry\r\n", ":1\r\n", "*1\r\n$6\r\nmember\r\n"};
    std::vector<std::string> wire(arg_r.begin(), arg_r.end());
    wire.insert(wire.end(), arg_r.begin(), arg_r.end());
    append_tx_replies(wire, arg_r);
    const std::string key("key\0binary", 10), member("member\0value", 12);
    constexpr auto min_i = (std::numeric_limits<std::int64_t>::min)(), max_i = (std::numeric_limits<std::int64_t>::max)();
    const auto arg_cmds = with_scripted_redis(std::move(wire), [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto r = connected.executor();
        EXPECT_EQ(co_await r.incr_by(key, min_i), 1);
        EXPECT_EQ(co_await r.decr_by(key, max_i), 2);
        EXPECT_EQ((co_await r.lrange(key, min_i, max_i)).size(), 1U);
        EXPECT_EQ(co_await r.zadd(key, -std::numeric_limits<double>::infinity(), member), 1);
        EXPECT_EQ((co_await r.zrange(key, max_i, min_i)).size(), 1U);
        const auto p = co_await r.pipeline().incr_by(key, min_i).decr_by(key, max_i).lrange(key, min_i, max_i).zadd(key, -std::numeric_limits<double>::infinity(), member).zrange(key, max_i, min_i).exec();
        const auto t = co_await r.multi().incr_by(key, min_i).decr_by(key, max_i).lrange(key, min_i, max_i).zadd(key, -std::numeric_limits<double>::infinity(), member).zrange(key, max_i, min_i).exec();
        for (const auto* b : {&p, &t}) {
            EXPECT_TRUE(b->size() == 5U && (*b)[0].integer() == 1 && (*b)[1].integer() == 2 && (*b)[2].array()[0].string() == "entry" && (*b)[3].integer() == 1 && (*b)[4].array()[0].string() == "member");
        }
    });
    expect_batch_commands(arg_cmds, {{"INCRBY", key, "-9223372036854775808"}, {"DECRBY", key, "9223372036854775807"}, {"LRANGE", key, "-9223372036854775808", "9223372036854775807"}, {"ZADD", key, "-inf", member}, {"ZRANGE", key, "9223372036854775807", "-9223372036854775808"}}, 2);

    constexpr std::array<std::string_view, 4> tbl_r{"*2\r\n$1\r\nv\r\n$-1\r\n", ":1\r\n", "*1\r\n$1\r\nf\r\n", "$1\r\nx\r\n"};
    std::vector<std::string> tbl_w(tbl_r.begin(), tbl_r.end());
    append_tx_replies(tbl_w, tbl_r);
    const auto tbl_cmds = with_scripted_redis(std::move(tbl_w), [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto r = connected.executor();
        const auto p = co_await r.pipeline().mget("a", "b").expire("a", std::chrono::seconds(30)).hmget("h", "f").lindex("l", -1).exec();
        const auto t = co_await r.multi().mget("a", "b").expire("a", std::chrono::seconds(30)).hmget("h", "f").lindex("l", -1).exec();
        for (const auto* b : {&p, &t}) {
            EXPECT_TRUE(b->size() == 4U && (*b)[0].array()[0].string() == "v" && (*b)[0].array()[1].is_null() && (*b)[1].integer() == 1 && (*b)[2].array().size() == 1U && (*b)[3].string() == "x");
        }
    });
    expect_batch_commands(tbl_cmds, {{"MGET", "a", "b"}, {"EXPIRE", "a", "30"}, {"HMGET", "h", "f"}, {"LINDEX", "l", "-1"}}, 1);
}

TEST(Ruvia, redis_batch_reply_slots_and_typed_exec_contracts) {
    for (const auto* malformed : {"*0\r\n", "*-1\r\n"}) {
        (void)with_scripted_redis({"+OK\r\n", "+QUEUED\r\n", malformed}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
            co_await expect_redis_error(connected.executor().multi().get("k").exec(), ruvia::backend_error_code::protocol_error);
        });
    }
    for (const auto* malformed : {"+OK\r\n", "$6\r\nQUEUED\r\n"}) {
        (void)with_scripted_redis({"+OK\r\n", malformed, "*1\r\n:1\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
            co_await expect_redis_error(connected.executor().multi().incr("k").exec(), ruvia::backend_error_code::protocol_error);
        });
    }

    using namespace std::chrono_literals;
    std::array<std::string_view, 8> slots{"+OK\r\n", "-WRONGTYPE wrong kind\r\n", "$-1\r\n", "+OK\r\n", "$0\r\n\r\n", "*0\r\n", "*3\r\n$0\r\n\r\n$-1\r\n$5\r\nvalue\r\n", ":1\r\n"};
    std::vector<std::string> wire(slots.begin(), slots.end());
    wire.emplace_back("$1\r\n1\r\n");
    slots.back() = ":2\r\n";
    append_tx_replies(wire, slots);
    wire.emplace_back("$1\r\n2\r\n");
    (void)with_scripted_redis(std::move(wire), [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto check = [](auto batch, ruvia::redis_executor ex, std::int64_t inc) -> ruvia::task<void> {
            const auto r = co_await std::move(batch).set("key", "value").hget("key", "f").get("missing").set("empty", "").get("empty").lrange("missing", 0, -1).mget("empty", "missing", "key").incr("counter").exec();
            EXPECT_TRUE(r.size() == 8U && r[0].string() == "OK" && r[1].is_error() && r[1].error().starts_with("WRONGTYPE ") && r[2].is_null() && r[4].string().empty() && r[5].array().empty() && r[6].array()[1].is_null() && r[6].array()[2].string() == "value" && r[7].integer() == inc);
            EXPECT_EQ(co_await ex.get("counter"), std::to_string(inc));
        };
        co_await check(redis.pipeline(), redis, 1);
        co_await check(redis.multi(), redis, 2);
    });

    (void)with_scripted_redis({"+PONG\r\n", "$5\r\nalpha\r\n", ":42\r\n", "$3\r\nold\r\n", ":1\r\n", "$3\r\none\r\n", "$-1\r\n", "+OK\r\n", "+QUEUED\r\n", "+QUEUED\r\n", "+QUEUED\r\n", "+QUEUED\r\n", "*4\r\n$-1\r\n$0\r\n\r\n-WRONGTYPE wrong\r\n:10\r\n", "$-1\r\n", "-WRONGTYPE raw\r\n", "+OK\r\n", "+QUEUED\r\n", "*0\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        auto pipe = redis.pipeline();
        pipe.ping().get("k1").incr("c").set("k2", "new", {.previous_value_ = ruvia::redis_set_previous_value_policy::return_}).command("WAIT", "1", "100");
        EXPECT_THROW(((void)std::move(pipe).exec_as<void, std::optional<std::string>>()), std::invalid_argument);
        EXPECT_THROW(((void)std::move(pipe).exec_as<void, std::int64_t, std::int64_t, ruvia::redis_set_result, ruvia::redis_value>()), std::invalid_argument);
        const auto res = co_await std::move(pipe).exec_as<void, std::optional<std::string>, std::int64_t, ruvia::redis_set_result, ruvia::redis_value>();
        EXPECT_TRUE(std::get<1>(res) == "alpha" && std::get<2>(res) == 42 && std::get<3>(res).applied() && std::get<3>(res).previous() == "old" && std::get<4>(res).integer() == 1);

        auto each_pipe = redis.pipeline();
        each_pipe.get("a").get("b");
        EXPECT_THROW((void)std::move(each_pipe).exec_each<std::int64_t>(), std::invalid_argument);
        EXPECT_EQ((co_await std::move(each_pipe).exec_each<std::optional<std::string>>()), (std::vector<std::optional<std::string>>{"one", std::nullopt}));

        const auto [miss, empty, err, count] = co_await redis.multi().get("m").get("e").hget("e", "f").incr("c").exec_as<std::optional<std::string>, std::optional<std::string>, ruvia::redis_value, std::int64_t>();
        EXPECT_TRUE(!miss && empty == "" && err.is_error() && err.error().starts_with("WRONGTYPE ") && count == 10);
        const auto raw = co_await redis.pipeline().get("m").incr("wt").exec_each<ruvia::redis_value>();
        EXPECT_TRUE(raw.size() == 2U && raw[0].is_null() && raw[1].is_error() && raw[1].error() == "WRONGTYPE raw");
        co_await expect_redis_error(redis.multi().get("m").exec_each<ruvia::redis_value>(), ruvia::backend_error_code::protocol_error);
    });
}

TEST(Ruvia, redis_positional_replies_require_one_slot_per_argument) {
    (void)with_scripted_redis({"*1\r\n$-1\r\n", "*1\r\n$-1\r\n", "*1\r\n$-1\r\n", "+OK\r\n", "+QUEUED\r\n", "*1\r\n*2\r\n:1\r\n:0\r\n", "-WRONGTYPE wrong kind\r\n", "+PONG\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        using values = std::vector<std::optional<std::string>>;
        co_await expect_redis_error(redis.mget("a", "a"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.pipeline().mget("a").hmget("h", "a", "b").exec_each<values>(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.multi().script_exists("digest").exec_as<std::vector<bool>>(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.hmget("h", "a"), ruvia::backend_error_code::command_failed);
        co_await redis.ping();
    });
}

TEST(Ruvia, redis_nullable_values_distinguish_bulk_data_from_status) {
    (void)with_scripted_redis({"+OK\r\n", "*2\r\n$-1\r\n+OK\r\n", "-WRONGTYPE not a string\r\n", "$2\r\nOK\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        co_await expect_redis_error(redis.get("key"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.mget("missing", "key"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.get("key"), ruvia::backend_error_code::command_failed);
        EXPECT_EQ(co_await redis.get("key"), "OK");
    });
}

TEST(Ruvia, redis_typed_string_replies_preserve_command_specific_kinds) {
    (void)with_scripted_redis({"%1\r\n+proto\r\n:3\r\n", "+PONG\r\n", "$4\r\nnone\r\n", "+OK\r\n", "+OK\r\n", "-ERR refused\r\n", "+none\r\n", "=8\r\ntxt:data\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        co_await expect_redis_error(redis.ping("PONG"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.pipeline().type("missing").exec_as<std::string>(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.script_load("return 1"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.info(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.type("k"), ruvia::backend_error_code::command_failed);
        EXPECT_EQ(co_await redis.type("missing"), "none");
        EXPECT_EQ(co_await redis.info(), "data");
    }, ruvia::redis_protocol_version::resp3);
}

TEST(Ruvia, redis_typed_status_distinguishes_rejection_from_malformed_reply) {
    (void)with_scripted_redis({"$-1\r\n", "$-1\r\n", "+OK\r\n", "$2\r\nOK\r\n", "+WRONG\r\n", "-ERR refused\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const auto skipped = co_await redis.set("k", "v", {.condition_ = ruvia::redis_set_condition::if_present});
        EXPECT_FALSE(skipped.applied());
        co_await expect_redis_error(redis.set("k", "v"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.set("k", "v", {.previous_value_ = ruvia::redis_set_previous_value_policy::return_}), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.pipeline().rename("a", "b").exec_as<void>(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.ping(), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.ping(), ruvia::backend_error_code::command_failed);
    });
}

TEST(Ruvia, redis_typed_reply_decoding_binary_infinities_and_malformed_shapes) {
    const auto zcmds = with_scripted_redis({":1\r\n", "$3\r\ninf\r\n", "$4\r\n-inf\r\n", "*4\r\n$1\r\na\r\n$4\r\n-inf\r\n$1\r\nb\r\n$3\r\ninf\r\n", ":2\r\n", "$3\r\nnan\r\n", "$5\r\n1e999\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto r = connected.executor();
        constexpr auto inf = std::numeric_limits<double>::infinity();
        EXPECT_EQ(co_await r.zadd("scores", inf, "b"), 1);
        EXPECT_EQ(co_await r.zscore("scores", "b"), inf);
        EXPECT_EQ(co_await r.zscore("scores", "a"), -inf);
        const auto ranked = co_await r.zrange_with_scores("scores", 0, -1);
        EXPECT_TRUE(ranked.size() == 2U && ranked[0].score() == -inf && ranked[1].score() == inf);
        EXPECT_EQ(co_await r.zcount("scores", -inf, inf), 2);
        const auto nan_v = co_await r.zscore("scores", "nan");
        EXPECT_TRUE(nan_v && std::isnan(*nan_v));
        co_await expect_redis_error(r.zscore("scores", "overflow"), ruvia::backend_error_code::protocol_error);
    });
    EXPECT_TRUE(zcmds.size() == 7U && zcmds[0] == (std::vector<std::string>{"ZADD", "scores", "+inf", "b"}) && zcmds[4] == (std::vector<std::string>{"ZCOUNT", "scores", "-inf", "+inf"}));

    (void)with_scripted_redis({"*3\r\n$1\r\na\r\n$-1\r\n$1\r\nc\r\n", "*1\r\n$-1\r\n", "*2\r\n$1\r\n0\r\n*1\r\n$-1\r\n", "$1\r\nv\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto r = connected.executor();
        co_await expect_redis_error(r.lrange("list", 0, -1), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(r.smembers("set"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(r.scan(), ruvia::backend_error_code::protocol_error);
        EXPECT_EQ(co_await r.get("key"), "v");
    });

    std::string key(128, 'k'), payload(64 * 1024 + 1, 'v');
    key[17] = '\0';
    payload[2048] = '\0';
    const auto bk = redis_bulk_reply(key), bp = redis_bulk_reply(payload), fields = resp_array({bk, bp}), scored = resp_array({bk, redis_bulk_reply("1.5")});
    const auto scan_f = [&](std::string_view v) {
        return resp_array({redis_bulk_reply("0"), v});
    };
    const auto stream_f = [&](std::string_view v) {
        return resp_array({resp_array({bk, resp_array({resp_array({redis_bulk_reply("1-0"), v})})})});
    };
    (void)with_scripted_redis({bp, bp, bp, resp_array({bp, "$-1\r\n", "$0\r\n\r\n"}), resp_array({bp, bk}), fields, scored, scan_f(resp_array({bk, bp})), scan_f(fields), scan_f(scored), stream_f(fields), resp_array({bp, ":1\r\n"}), scan_f(resp_array({bk})), stream_f(resp_array({bk})), bp, ":1\r\n", "$-1\r\n"}, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto r = connected.executor();
        const auto prev = co_await r.set(key, "new", {.previous_value_ = ruvia::redis_set_previous_value_policy::return_});
        const std::array<std::string_view, 3> keys{key, "missing", "empty"};
        const std::array streams{ruvia::redis_stream_read_view{.stream_ = key, .id_ = ">"}};
        EXPECT_EQ(co_await r.get(key), payload);
        EXPECT_EQ(co_await r.ping(payload), payload);
        EXPECT_TRUE(prev.applied() && prev.previous() == payload);
        EXPECT_EQ(co_await r.mget(keys), (std::vector<std::optional<std::string>>{payload, std::nullopt, ""}));
        EXPECT_EQ(co_await r.lrange(key, 0, -1), (std::vector<std::string>{payload, key}));
        const auto h = co_await r.hget_all(key);
        const auto z = co_await r.zrange_with_scores(key, 0, -1);
        const auto sc = co_await r.scan();
        const auto hsc = co_await r.hscan(key);
        const auto zsc = co_await r.zscan(key);
        const auto grp = co_await r.xread_group("g", "c", streams);
        EXPECT_TRUE(h.size() == 1U && h[0].key() == key && h[0].value() == payload && z.size() == 1U && z[0].value() == key && z[0].score() == 1.5 && sc.done() && sc.entries()[1] == payload && hsc.done() && hsc.entries()[0].value() == payload && zsc.done() && zsc.entries()[0].score() == 1.5 && grp && (*grp)[0].entries()[0].fields()[0].value() == payload);
        co_await expect_redis_error(r.lrange(key, 0, -1), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(r.hscan(key), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(r.xread_group("g", "c", streams), ruvia::backend_error_code::protocol_error);
        EXPECT_EQ(co_await r.get(key), payload);
        co_await expect_redis_error(r.get(key), ruvia::backend_error_code::protocol_error);
        EXPECT_FALSE((co_await r.get("missing")).has_value());
    });

    const std::string_view bin("a\0\r\nb", 5);
    std::string big(24 * 1024, 'x');
    big.replace(8190, bin.size(), bin);
    std::optional<ruvia::redis_value> retained;
    (void)with_scripted_redis({"*3\r\n" + redis_bulk_reply(big) + "*4\r\n$-1\r\n" + redis_bulk_reply(bin) + ":-9223372036854775808\r\n*0\r\n$0\r\n\r\n", "+PONG\r\n"}, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        retained.emplace(co_await connected.executor().command("EVAL", "return {}", "0", big, bin));
        co_await connected.executor().ping();
    });
    ASSERT_TRUE(retained && retained->is_array() && retained->array().size() == 3U);
    const auto root = retained->array(), nested = root[1].array();
    EXPECT_TRUE(root[0].string() == big && nested.size() == 4U && nested[0].is_null() && nested[1].string() == bin && nested[2].integer() == (std::numeric_limits<std::int64_t>::min)() && nested[3].array().empty() && root[2].string().empty());
}

TEST(Ruvia, redis_result_types_ownership_moves_and_zero_copy_take) {
    const std::string sname(120, 's'), fname(128, 'f'), fval(256, 'v'), kname(128, 'k'), mname(128, 'm');
    std::string prev_text(4096, 'v');
    prev_text[17] = '\0';
    const auto bf = redis_bulk_reply(fname), bv = redis_bulk_reply(fval);
    const auto grp_wire = "*2\r\n*2\r\n" + redis_bulk_reply(sname) + "*2\r\n*2\r\n$3\r\n1-0\r\n*2\r\n" + bf + bv + "*2\r\n$3\r\n2-0\r\n$-1\r\n*2\r\n$4\r\nseed\r\n*1\r\n*2\r\n$3\r\n3-0\r\n*0\r\n";
    (void)with_scripted_redis({"*2\r\n*1\r\n" + bv + ":42\r\n", ":7\r\n", grp_wire, "*0\r\n", "*2\r\n$2\r\n12\r\n*2\r\n" + redis_bulk_reply(kname) + "$6\r\nsecond\r\n", "*2\r\n$1\r\n0\r\n*0\r\n", "*2\r\n$1\r\n0\r\n*2\r\n" + bf + bv, "*2\r\n$1\r\n5\r\n*2\r\n" + redis_bulk_reply(std::string(120, 'x')) + redis_bulk_reply(std::string(120, 'y')), "*2\r\n$1\r\n9\r\n*2\r\n" + redis_bulk_reply(mname) + "$3\r\n1.5\r\n", "*2\r\n$1\r\n0\r\n*2\r\n" + redis_bulk_reply(std::string(120, 'z')) + "$3\r\n2.5\r\n", redis_bulk_reply(prev_text), "$0\r\n\r\n", "$-1\r\n", bv, "-" + std::string(160, 'e') + "\r\n", "*1\r\n" + bv}, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto r = connected.executor();
        const auto val = co_await r.command("T", "n"), val_seed = co_await r.command("T", "i");
        const std::array streams{ruvia::redis_stream_read_view{.stream_ = sname, .id_ = "0"}};
        auto grp = co_await r.xread_group("g", "c", streams), grp_seed = co_await r.xread_group("g", "c", streams);
        auto sc = co_await r.scan(), sc_seed = co_await r.scan();
        auto hsc = co_await r.hscan("h"), hsc_seed = co_await r.hscan("h");
        auto zsc = co_await r.zscan("z"), zsc_seed = co_await r.zscan("z");

        check_moves(val, val_seed, [&](const ruvia::redis_value& v) {
            EXPECT_TRUE(v.array().size() == 2U && v.array()[0].array()[0].string() == fval && v.array()[1].integer() == 42);
        });
        check_moves((*grp)[0].entries()[0], (*grp)[0].entries()[1], [&](const ruvia::redis_stream_entry& e) {
            EXPECT_TRUE(e.id() == "1-0" && e.fields().size() == 1U && e.fields()[0].value() == fval);
        });
        check_moves((*grp)[0], (*grp)[1], [&](const ruvia::redis_stream_read_result& s) {
            EXPECT_TRUE(s.stream() == sname && s.entries().size() == 2U && s.entries()[1].fields().empty());
        });
        check_moves(hsc.entries()[0], hsc_seed.entries()[0], [&](const ruvia::redis_key_value& kv) {
            EXPECT_TRUE(kv.key() == fname && kv.value() == fval);
        });
        check_moves(zsc.entries()[0], zsc_seed.entries()[0], [&](const ruvia::redis_scored_value& sv) {
            EXPECT_TRUE(sv.value() == mname && sv.score() == 1.5);
        });

        *grp_seed = std::move(*grp);
        const auto sc_cur = sc.next_cursor(), hsc_cur = hsc.next_cursor(), zsc_cur = zsc.next_cursor();
        sc_seed = std::move(sc);
        hsc_seed = std::move(hsc);
        zsc_seed = std::move(zsc);
        EXPECT_TRUE(grp_seed->size() == 2U && (*grp_seed)[0].stream() == sname && (*grp_seed)[1].stream() == "seed" && !sc_seed.done() && sc_seed.next_cursor() == sc_cur && sc_seed.entries()[0] == kname && hsc_seed.done() && hsc_seed.next_cursor() == hsc_cur && hsc_seed.entries()[0].value() == fval && !zsc_seed.done() && zsc_seed.next_cursor() == zsc_cur && zsc_seed.entries()[0].value() == mname);

        const ruvia::redis_set_options opts{.condition_ = ruvia::redis_set_condition::if_absent, .previous_value_ = ruvia::redis_set_previous_value_policy::return_};
        const auto wt = co_await r.set("k", "r", opts), et = co_await r.set("k", "r", opts), ab = co_await r.set("k", "r", opts);
        const ruvia::redis_set_result cp(wt);
        auto dst = ab;
        EXPECT_TRUE(!cp.applied() && cp.previous() == prev_text && dst.applied() && !dst.previous());
        dst = wt;
        EXPECT_EQ(dst.previous(), std::optional<std::string_view>(prev_text));
        dst = et;
        EXPECT_TRUE(dst.previous() && dst.previous()->empty());
        auto mv = wt;
        dst = std::move(mv);
        EXPECT_EQ(dst.previous(), std::optional<std::string_view>(prev_text));

        auto sr = co_await r.command("GET", "k"), er = co_await r.command("GET", "k"), ar = co_await r.command("MGET", "k");
        const char *sp = sr.string().data(), *ep = er.error().data(), *elem_p = ar.array()[0].string().data();
        const auto* ap = ar.array().data();
        EXPECT_TRUE(std::move(sr).take_string().data() == sp && sr.is_null() && std::move(er).take_error().data() == ep && er.is_null());
        auto taken = std::move(ar).take_array();
        EXPECT_TRUE(taken.data() == ap && taken.size() == 1U && std::move(taken[0]).take_string().data() == elem_p && ar.is_null());
        EXPECT_THROW((void)std::move(ar).take_array(), std::logic_error);
    });
}

TEST(Ruvia, redis_hello_requires_unambiguous_negotiated_protocol) {
    using enum ruvia::redis_protocol_version;
    for (const auto& [version, reply] : std::array<std::pair<ruvia::redis_protocol_version, const char*>, 6>{{
             {resp2, "*3\r\n+proto\r\n:2\r\n+server\r\n"},
             {resp2, "*2\r\n+proto\r\n:2\r\n+OK\r\n"},
             {resp3, "*2\r\n+proto\r\n:3\r\n"},
             {resp3, "%1\r\n+proto\r\n:2\r\n"},
             {resp3, "%1\r\n+server\r\n+redis\r\n"},
             {resp3, "%2\r\n+proto\r\n:3\r\n+proto\r\n:2\r\n"},
         }}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        scripted_redis_peer peer({reply});
        ruvia::redis_client client(worker.worker(), ruvia::test::redis_peer_config(peer.port(), version));
        ruvia::test::run_worker_tasks(worker, [](ruvia::redis_client& c) -> ruvia::task<void> {
            co_await expect_redis_error(c.connect(), ruvia::backend_error_code::protocol_error);
            co_await c.shutdown();
        }(client));
        peer.join();
    }

    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    scripted_redis_peer peer({"*4\r\n+server\r\n+redis\r\n+proto\r\n:2\r\n", "+PONG\r\n"});
    ruvia::redis_client client(worker.worker(), ruvia::test::redis_peer_config(peer.port(), resp2));
    ruvia::test::drive_backend_client(worker, client, [](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto pong = co_await c.executor().command("PING");
        EXPECT_EQ(pong.string(), "PONG");
    });
    peer.join();
}

TEST(Ruvia, redis_hello_selects_reply_format_against_live_redis) {
    const auto port = ruvia::test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT to an isolated Redis instance";
    }
    for (const auto version : {ruvia::redis_protocol_version::resp2, ruvia::redis_protocol_version::resp3}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        ruvia::redis_client client(worker.worker(), ruvia::test::redis_peer_config(*port, version));
        ruvia::test::drive_backend_client(worker, client, [version](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto key = ruvia::test::isolated_name("ruvia:hello:absent");
            const auto reply = co_await connected.executor().command("HGETALL", key);
            if (version == ruvia::redis_protocol_version::resp3) {
                EXPECT_TRUE(reply.is_map() && reply.map().empty());
            } else {
                EXPECT_TRUE(reply.is_array() && reply.array().empty());
            }
            const auto redis = connected.executor();
            EXPECT_EQ(co_await redis.zadd(key, 1e-100, "tiny"), 1);
            const auto score = co_await redis.command("ZSCORE", key, "tiny");
            EXPECT_EQ(score.as<double>(), 1e-100);
            const auto narrowed = score.try_as<float>();
            EXPECT_TRUE(!narrowed && narrowed.error().code() == ruvia::conversion_error::code_type::out_of_range);
            co_await expect_conversion_error(redis.command<float>("ZSCORE", key, "tiny"), ruvia::conversion_error::code_type::out_of_range);
            EXPECT_EQ(co_await redis.del(key), 1);
        });
    }
}

TEST(Ruvia, redis_resp3_typed_collections_distinguish_arrays_sets_and_pushes) {
    (void)with_scripted_redis({"%1\r\n+proto\r\n:3\r\n", "~1\r\n+a\r\n", "~1\r\n+a\r\n", ">1\r\n+a\r\n", "*1\r\n~2\r\n+a\r\n,1\r\n"}, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        EXPECT_EQ(co_await redis.smembers("set"), std::vector<std::string>{"a"});
        co_await expect_redis_error(redis.lrange("list", 0, -1), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.smembers("set"), ruvia::backend_error_code::protocol_error);
        co_await expect_redis_error(redis.zrange_with_scores("scores", 0, -1), ruvia::backend_error_code::protocol_error);
    }, ruvia::redis_protocol_version::resp3);
}

TEST(Ruvia, redis_resp3_big_numbers_require_digits) {
    const std::string hello = "%1\r\n$5\r\nproto\r\n:3\r\n";
    (void)with_scripted_redis({hello, "(-9223372036854775809\r\n", "(\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        const auto r = c.executor();
        const auto value = co_await r.command("GET", "large");
        EXPECT_TRUE(value.is_big_number() && value.as<std::string>() == "-9223372036854775809");
        co_await expect_redis_error(r.command("GET", "empty"), ruvia::backend_error_code::protocol_error);
    }, ruvia::redis_protocol_version::resp3);
    (void)with_scripted_redis({hello, "*1\r\n(-\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        co_await expect_redis_error(c.executor().command<std::vector<std::string>>("LRANGE", "numbers", "0", "-1"), ruvia::backend_error_code::protocol_error);
    }, ruvia::redis_protocol_version::resp3);
}

TEST(Ruvia, redis_resp3_handshake_conversions_and_direct_unpack) {
    using namespace std::chrono_literals;
    using enum ruvia::conversion_error::code_type;
    {
        ruvia::worker_pool pool({.worker_count_ = 1});
        const ruvia::redis_config bad{.host_ = "127.0.0.1", .port_ = 6379, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .protocol_version_ = static_cast<ruvia::redis_protocol_version>(99)};
        EXPECT_THROW((void)ruvia::redis_client(pool.worker(0), bad), std::invalid_argument);
        ruvia::test_app app;
        EXPECT_THROW(app.install(ruvia::use_redis(bad)), std::invalid_argument);
        pool.join();
    }
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        scripted_redis_peer peer({"-ERR sensitive-server-detail\r\n"});
        ruvia::redis_client client(worker.worker(), ruvia::test::redis_peer_config(peer.port(), ruvia::redis_protocol_version::resp3));
        bool sanitized = false;
        ruvia::test::run_worker_tasks(worker, [](ruvia::redis_client& c, bool& ok) -> ruvia::task<void> {
            try {
                co_await c.connect();
            } catch (const ruvia::redis_error& err) {
                ok = err.code() == ruvia::backend_error_code::connect_failed && std::string_view(err.what()).find("sensitive-server-detail") == std::string_view::npos;
            }
            co_await c.shutdown();
        }(client, sanitized));
        peer.join();
        EXPECT_TRUE(sanitized);
    }

    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    scripted_redis_peer peer({"+OK\r\n", "%1\r\n$5\r\nproto\r\n:3\r\n", "+OK\r\n", "%6\r\n$4\r\nflag\r\n#t\r\n$5\r\nratio\r\n,3.5\r\n$3\r\nbig\r\n(12345\r\n$4\r\nverb\r\n=10\r\ntxt:hello!\r\n$4\r\ntags\r\n~2\r\n+a\r\n+b\r\n$4\r\nnone\r\n_\r\n", "%2\r\n$4\r\nhits\r\n:42\r\n$6\r\nmisses\r\n:7\r\n", "~2\r\n$5\r\nalpha\r\n$4\r\nbeta\r\n", ",1e40\r\n", ",-1e40\r\n", ",1e40\r\n", ",-1e40\r\n", "+abc\r\n", "$4\r\n1e40\r\n", "=10\r\ntxt:1e-100\r\n", "$5\r\n1e40x\r\n", "*2\r\n#t\r\n,1\r\n", "*2\r\n_\r\n,2\r\n", "*5\r\n$3\r\ninf\r\n+-inf\r\n=7\r\ntxt:nan\r\n+2.5\r\n,inf\r\n", ",not-a-double\r\n"});
    auto cfg = ruvia::test::redis_peer_config(peer.port(), ruvia::redis_protocol_version::resp3);
    cfg.username_ = "acl-user";
    cfg.password_ = "s3cr3t";
    cfg.database_ = 2;
    ruvia::redis_client client(worker.worker(), cfg);
    ruvia::test::drive_backend_client(worker, client, [](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto r = connected.executor().with_options({.timeout_ = 5s});
        const auto m = co_await r.command("HGETALL", "meta");
        EXPECT_TRUE(m.is_map() && m.map().size() == 6U);
        if (m.is_map() && m.map().size() == 6U) {
            const auto& e = m.map();
            const auto flag = e[0].value_.try_as<bool>();
            const auto invalid_integer = e[0].value_.try_as<std::int64_t>();
            EXPECT_TRUE(e[0].value_.is_boolean() && flag && *flag == true && !invalid_integer && invalid_integer.error().code() == invalid_format);
            const auto ratio = e[1].value_.try_as<double>();
            EXPECT_TRUE(e[1].value_.is_double() && ratio && *ratio == 3.5 && !e[1].value_.try_as<std::int64_t>());
            const auto big = e[2].value_.try_as<std::int64_t>();
            const auto narrow = e[2].value_.try_as<std::int8_t>();
            EXPECT_TRUE(e[2].value_.is_big_number() && big && *big == 12345 && !narrow && narrow.error().code() == out_of_range);
            const auto text = e[3].value_.try_as<std::string_view>();
            EXPECT_TRUE(e[3].value_.is_verbatim_string() && e[3].value_.verbatim_format() == "txt" && text && *text == "hello!");
            const auto nil = e[5].value_.try_as<std::int64_t>();
            EXPECT_TRUE(e[4].value_.is_set() && e[4].value_.set().size() == 2U && e[5].value_.is_null() && nil && !*nil);
        }

        const auto umap = co_await r.command<std::unordered_map<std::string, std::int64_t>>("HGETALL", "c");
        EXPECT_TRUE(umap.size() == 2U && umap.at("hits") == 42 && umap.at("misses") == 7);
        EXPECT_EQ((co_await r.command<std::vector<std::string>>("SMEMBERS", "i")), (std::vector<std::string>{"alpha", "beta"}));

        const auto pos = co_await r.command("ZSCORE", "s", "m1"), neg = co_await r.command("ZSCORE", "s", "m2");
        EXPECT_TRUE(pos.is_double() && pos.as<double>() == 1e40);
        EXPECT_THROW((void)pos.as<float>(), ruvia::conversion_error);
        EXPECT_THROW((void)neg.as<float>(), ruvia::conversion_error);
        co_await expect_conversion_error(r.command<float>("ZSCORE", "s", "m3"), out_of_range);
        co_await expect_conversion_error(r.command<std::optional<float>>("ZSCORE", "s", "m4"), out_of_range);
        co_await expect_conversion_error(r.command<float>("GET", "bad"), invalid_format);
        co_await expect_conversion_error(r.command<float>("GET", "ovf"), out_of_range);
        co_await expect_conversion_error(r.command<float>("GET", "udf"), out_of_range);
        co_await expect_conversion_error(r.command<float>("GET", "trl"), invalid_format);
        co_await expect_conversion_error(r.command<std::vector<double>>("LRANGE", "b", "0", "-1"), invalid_format);
        co_await expect_redis_error(r.command<std::vector<double>>("LRANGE", "n", "0", "-1"), ruvia::backend_error_code::protocol_error);
        const auto vals = co_await r.command<std::vector<double>>("LRANGE", "v", "0", "-1");
        const double inf = std::numeric_limits<double>::infinity();
        EXPECT_TRUE(vals.size() == 5U && vals[0] == inf && vals[1] == -inf && std::isnan(vals[2]) && vals[3] == 2.5 && vals[4] == inf);
        co_await expect_redis_error(r.command<double>("GET", "wire"), ruvia::backend_error_code::protocol_error);
    });
    peer.join();
    ASSERT_GE(peer.commands().size(), 3U);
    EXPECT_TRUE(peer.commands()[0] == (std::vector<std::string>{"AUTH", "acl-user", "s3cr3t"}) && peer.commands()[1] == (std::vector<std::string>{"HELLO", "3"}) && peer.commands()[2] == (std::vector<std::string>{"SELECT", "2"}));
}

}  // namespace redis_client_test
