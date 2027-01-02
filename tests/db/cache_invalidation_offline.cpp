#include <algorithm>
#include <array>
#include <barrier>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <map>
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

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/context.h"
#include "ruvia/db_client.h"
#include "ruvia/db_installer.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_repository.h"
#include "ruvia/move_only_function.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_timer.h"
#ifdef RUVIA_ENABLE_REDIS
#include "db/redis_client_test_support.h"
#include "db/redis_peer.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#endif
#include "db/backend_peer_result.h"
#include "db/cache_test_support.h"
#include "worker_task_fixture.h"

namespace query_cache_test {
namespace {

template <typename result_type>
ruvia::task<void> expect_failure(ruvia::task<result_type> operation, ruvia::backend_error_code expected) {
    try {
        (void)co_await std::move(operation);
        ADD_FAILURE() << "expected the cache operation to fail";
    } catch (const ruvia::db_error& error) {
        EXPECT_EQ(error.code(), expected);
    }
}

#if defined(RUVIA_ENABLE_POSTGRESQL) && defined(RUVIA_ENABLE_REDIS)
class redis_store_peer final {
public:
    explicit redis_store_peer(std::optional<std::string> script_reply = std::nullopt) :
        acceptor_(io_, {asio::ip::address_v4::loopback(), 0}),
        work_(asio::make_work_guard(io_)),
        script_reply_(std::move(script_reply)) {
        asio::co_spawn(io_, accept_all(), [this](std::exception_ptr f) {
            if (f && !failure_) {
                failure_ = f;
            }
        });
        thread_ = std::thread([this] {
            io_.run();
        });
    }
    ~redis_store_peer() {
        asio::post(io_, [this] {
            closing_ = true;
            std::error_code ec;
            acceptor_.close(ec);
            for (const auto& s : sockets_) {
                s->close(ec);
            }
            work_.reset();
        });
        thread_.join();
        ruvia::test::check_backend_peer("Redis cache store", failure_, false);
    }
    [[nodiscard]] std::uint16_t port() const {
        return port_;
    }
    void poison_reads(std::string v) {
        sync([this, v = std::move(v)]() mutable {
            poison_ = std::move(v);
        });
    }
    void stall_next_read(ruvia::move_only_function<void()> cb) {
        sync([this, cb = std::move(cb)]() mutable {
            on_read_ = std::move(cb);
        });
    }
    [[nodiscard]] std::size_t key_count() {
        std::size_t n = 0;
        sync([this, &n] {
            if (failure_) {
                std::rethrow_exception(failure_);
            }
            n = store_.size();
        });
        return n;
    }

private:
    using sock = asio::ip::tcp::socket;
    template <typename fn_t>
    void sync(fn_t&& fn) {
        std::promise<void> done;
        auto fut = done.get_future();
        asio::post(io_, [&done, f = std::forward<fn_t>(fn)]() mutable {
            try {
                f();
                done.set_value();
            } catch (...) {
                done.set_exception(std::current_exception());
            }
        });
        fut.get();
    }
    static bool scan_matches(std::string_view key, std::string_view pat) {
        while (!pat.empty()) {
            char ch = pat.front();
            pat.remove_prefix(1);
            if (ch == '*' && pat.empty()) {
                return true;
            }
            if (key.empty()) {
                return false;
            }
            const bool wild = ch == '?';
            if (ch == '\\' && !pat.empty()) {
                ch = pat.front();
                pat.remove_prefix(1);
            }
            if (!wild && ch != key.front()) {
                return false;
            }
            key.remove_prefix(1);
        }
        return key.empty();
    }
    static bool is_snapshot(const std::vector<std::string>& a) {
        return a.size() >= 4 && a[0] == "EVAL" && a[1].find("GET") != std::string::npos &&
            a[1].find("SET") == std::string::npos && a[1].find("INCR") == std::string::npos;
    }
    std::string execute(std::vector<std::string>& a) {
        if (a.empty()) {
            return "-ERR empty\r\n";
        }
        std::ranges::transform(a[0], a[0].begin(), [](unsigned char c) {
            return static_cast<char>(std::toupper(c));
        });
        const auto& n = a[0];
        if (n == "GET" && a.size() == 2) {
            const auto it = store_.find(a[1]);
            return it == store_.end() ? "$-1\r\n" : ruvia::test::redis_bulk_reply(it->second);
        }
        if (n == "SET" && (a.size() == 3 || (a.size() == 5 && a[3] == "PX"))) {
            if (a.size() == 5 && std::stoll(a[4]) <= 0) {
                return "-ERR invalid expire time\r\n";
            }
            store_.insert_or_assign(std::move(a[1]), std::move(a[2]));
            return "+OK\r\n";
        }
        if (n == "DEL" && a.size() >= 2) {
            std::size_t k = 0;
            for (std::size_t i = 1; i < a.size(); ++i) {
                k += store_.erase(a[i]);
            }
            return ":" + std::to_string(k) + "\r\n";
        }
        if (n == "SCAN" && a.size() == 6 && a[1] == "0" && a[2] == "MATCH" && a[3].ends_with('*') && a[4] == "COUNT") {
            std::string body;
            std::size_t k = 0;
            for (const auto& [key, _] : store_) {
                if (scan_matches(key, a[3])) {
                    body.append(ruvia::test::redis_bulk_reply(key));
                    ++k;
                }
            }
            return "*2\r\n$1\r\n0\r\n*" + std::to_string(k) + "\r\n" + body;
        }
        if (is_snapshot(a)) {
            std::string r = "*" + std::to_string(a.size() - 3) + "\r\n";
            for (std::size_t i = 3; i < a.size(); ++i) {
                if (poison_ && i == 3) {
                    r.append(ruvia::test::redis_bulk_reply(*poison_));
                    continue;
                }
                const auto it = store_.find(a[i]);
                r.append(it == store_.end() ? "$-1\r\n" : ruvia::test::redis_bulk_reply(it->second));
            }
            return r;
        }
        if (n == "EVALSHA") {
            return "-NOSCRIPT No matching script. Please use EVAL.\r\n";
        }
        if (n == "EVAL" && a.size() >= 3) {
            if (script_reply_) {
                return *script_reply_;
            }
            const auto kc = static_cast<std::size_t>(std::stoull(a[2]));
            const auto off = 3 + kc;
            if (off > a.size()) {
                return "-ERR wrong args\r\n";
            }
            if (a[1].find("INCR") != std::string::npos) {
                for (std::size_t i = 0; i < kc; ++i) {
                    const auto it = store_.find(a[3 + i]);
                    store_.insert_or_assign(a[3 + i], std::to_string((it == store_.end() ? 0ULL : std::stoull(it->second)) + 1));
                }
                return ":" + std::to_string(kc) + "\r\n";
            }
            if (a[1].find("SET") != std::string::npos && kc >= 1 && a.size() == off + 2 + (kc - 1)) {
                for (std::size_t i = 1; i < kc; ++i) {
                    const auto it = store_.find(a[3 + i]);
                    if ((it == store_.end() ? std::string_view("0") : std::string_view(it->second)) != a[off + 1 + i]) {
                        return ":0\r\n";
                    }
                }
                store_.insert_or_assign(std::move(a[3]), std::move(a[off]));
                return ":1\r\n";
            }
        }
        return "-ERR unsupported\r\n";
    }
    asio::awaitable<void> accept_all() {
        try {
            for (;;) {
                auto s = std::make_shared<sock>(io_);
                co_await acceptor_.async_accept(*s, asio::use_awaitable);
                sockets_.push_back(s);
                asio::co_spawn(io_, serve(s), [this](std::exception_ptr f) {
                    if (f && !failure_) {
                        failure_ = f;
                    }
                });
            }
        } catch (const std::system_error& e) {
            if (!ruvia::test::backend_peer_disconnected(e.code(), closing_)) {
                throw;
            }
        }
    }
    asio::awaitable<void> serve(std::shared_ptr<sock> s) {
        ruvia::test::redis_command_reader reader;
        try {
            for (;;) {
                auto a = co_await reader.read(*s);
                if (on_read_ && is_snapshot(a)) {
                    std::exchange(on_read_, {})();
                    continue;
                }
                const auto rep = execute(a);
                co_await asio::async_write(*s, asio::buffer(rep), asio::use_awaitable);
            }
        } catch (const std::system_error& e) {
            if (!ruvia::test::backend_peer_disconnected(e.code(), closing_)) {
                throw;
            }
        }
    }
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    const std::uint16_t port_{acceptor_.local_endpoint().port()};
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::vector<std::shared_ptr<sock>> sockets_;
    std::map<std::string, std::string, std::less<>> store_;
    std::optional<std::string> poison_, script_reply_;
    ruvia::move_only_function<void()> on_read_;
    std::exception_ptr failure_;
    bool closing_{false};
    std::thread thread_;
};

template <typename fn_t>
void run_with_redis_cache(redis_store_peer& rpeer, const ruvia::db_config& dcfg, fn_t&& fn, ruvia::db_cache_config ccfg = {}, std::optional<ruvia::positive_size> max_rep = ruvia::redis_config{}.max_reply_bytes_) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment att(io);
    auto rcfg = ruvia::test::redis_peer_config(rpeer.port());
    rcfg.max_reply_bytes_ = max_rep;
    ruvia::redis_client rc(att.worker(), rcfg);
    ruvia::test::drive_backend_client(att, rc, [&](ruvia::redis_client& connected_rc) -> ruvia::task<void> {
        auto store = connected_rc.executor();
        ruvia::db_client db(att.worker(), dcfg, store, ccfg);
        auto run = [&](ruvia::db_client& connected_db) -> ruvia::task<void> {
            co_await fn(connected_db, store);
        };
        co_await ruvia::test::exercise_backend_client(db, run);
    });
}
#endif

}  // namespace

TEST(Ruvia, db_query_result_cache_batch_observes_cancellation_during_last_removal) {
    using namespace ruvia;
    test::run_on_loop([](const worker_ref&) -> task<void> {
        memory_query_cache_store store;
        stop_source stop;
        store.before_next_remove_ = [&stop]() -> task<void> {
            stop.request_stop();
            co_return;
        };
        std::vector<std::string> keys{"only"};
        co_await expect_failure(store.remove_many(std::move(keys), {.stop_token_ = stop.token()}), backend_error_code::cancelled);
    });
}

TEST(Ruvia, db_query_result_cache_memory_shared_lifetime_limits_and_expiration) {
    using namespace ruvia;
    EXPECT_THROW((void)make_memory_query_cache_store({.capacity_ = 0}), std::invalid_argument);
    test::run_on_loop([](const worker_ref& worker) -> task<void> {
        auto store = make_memory_query_cache_store({.capacity_ = 2, .shard_count_ = 1, .max_entry_bytes_ = 4});
        EXPECT_THROW((void)store->compare_and_set("a", "v", std::chrono::milliseconds::zero(), {}), std::invalid_argument);
        std::string key = "a", payload("a\0bc", 4);
        auto pending = store->compare_and_set(key, payload, (std::chrono::milliseconds::max)(), {});
        key.clear();
        payload.clear();
        EXPECT_FALSE(store->get_shared("a").value().value_);
        EXPECT_TRUE(co_await std::move(pending));
        const auto held = store->get_shared("a").value().value_;
        EXPECT_TRUE(co_await store->compare_and_set("b", "B", cache_lifetime, {}));
        EXPECT_FALSE(co_await store->compare_and_set("a", "12345", cache_lifetime, {}));
        EXPECT_EQ(store->get_shared("a").value().value_, held);
        EXPECT_TRUE(co_await store->compare_and_set("c", "C", cache_lifetime, {}));
        EXPECT_FALSE((co_await store->get("b")).value_);
        EXPECT_EQ((co_await store->get("a")).value_, held);
        EXPECT_TRUE(co_await store->compare_and_set("a", "new", cache_lifetime, {}));
        const auto updated = co_await store->get("a");
        EXPECT_TRUE(updated.value_ && *updated.value_ == "new");
        co_await store->clear_prefix("a");
        EXPECT_FALSE(store->get_shared("a").value().value_);
        const auto retained = co_await store->get("c");
        EXPECT_TRUE(retained.value_ && *retained.value_ == "C");
        EXPECT_TRUE(co_await store->compare_and_set("expiring", "v", std::chrono::milliseconds(1), {}));
        (void)co_await sleep_for(worker, std::chrono::milliseconds(2));
        EXPECT_FALSE(store->get_shared("expiring").value().value_);
        store.reset();
        EXPECT_TRUE(held && *held == std::string_view("a\0bc", 4));
    });
}

TEST(Ruvia, db_query_result_cache_memory_fences_delayed_writes_and_keeps_generations) {
    using namespace ruvia;
    test::run_on_loop([](const worker_ref&) -> task<void> {
        const auto store = make_memory_query_cache_store({.capacity_ = 1});
        const std::string_view key_views[]{"table:a", "table:b"};
        const std::vector<std::string> keys{"table:a", "table:b"};
        const std::vector<db_cache_generation_expectation> original{{keys[0], 0}, {keys[1], 0}};
        auto stale = store->compare_and_set("page", "stale", cache_lifetime, original);
        co_await store->advance_generations({keys[1]});
        co_await store->clear_prefix("");
        EXPECT_FALSE(co_await std::move(stale));
        const auto missed = store->get_shared("page", key_views).value();
        EXPECT_FALSE(missed.value_);
        EXPECT_EQ(missed.generations_, (std::vector<std::uint64_t>{0, 1}));
        const std::vector<db_cache_generation_expectation> current{{keys[0], 0}, {keys[1], 1}};
        EXPECT_TRUE(co_await store->compare_and_set("page", "fresh", cache_lifetime, current));
        EXPECT_FALSE(co_await store->compare_and_set("page", "stale", cache_lifetime, original));
        const auto fresh = co_await store->get("page", keys);
        EXPECT_TRUE(fresh.value_ && *fresh.value_ == "fresh");
        EXPECT_EQ(fresh.generations_, missed.generations_);
        EXPECT_TRUE(co_await store->compare_and_set("other", "value", cache_lifetime, {}));
        EXPECT_FALSE(store->get_shared("page").value().value_);
        EXPECT_EQ((co_await store->get(std::nullopt, keys)).generations_, missed.generations_);
        stop_source stopped;
        stopped.request_stop();
        EXPECT_THROW(co_await store->remove("other", {.stop_token_ = stopped.token()}), db_error);
        const auto other = co_await store->get("other");
        EXPECT_TRUE(other.value_ && *other.value_ == "value");
    });
}

TEST(Ruvia, db_query_result_cache_memory_cold_snapshot_owns_inputs_and_observes_start_time) {
    using namespace ruvia;
    test::run_on_loop([](const worker_ref&) -> task<void> {
        auto store = make_memory_query_cache_store();
        auto pending = [&] {
            const std::string name = "records", key = "page";
            return store->get(key, {name, "missing", name});
        }();
        co_await store->advance_generations({"records"});
        EXPECT_TRUE(co_await store->compare_and_set("page", "latest", cache_lifetime, {}));
        const auto held = store->get_shared("page").value().value_;
        auto remove = store->remove_many({"missing", "page"});
        auto after = store->get("page");
        store.reset();
        const auto snapshot = co_await std::move(pending);
        EXPECT_TRUE(held && snapshot.value_ == held);
        EXPECT_EQ(snapshot.generations_, (std::vector<std::uint64_t>{1, 0, 1}));
        co_await std::move(remove);
        EXPECT_FALSE((co_await std::move(after)).value_);
    });
}

TEST(Ruvia, db_query_result_cache_memory_cross_worker_atomic_snapshots) {
    using namespace ruvia;
    const auto store = make_memory_query_cache_store();
    const std::string_view key_views[]{"first", "second"};
    const std::vector<std::string> keys{"first", "second"};
    std::barrier<> start(2);
    const auto writer = [&start, &store, &keys, &key_views] {
        start.arrive_and_wait();
        bool consistent = true;
        test::run_on_loop([&store, &keys, &key_views, &consistent](const worker_ref&) -> task<void> {
            for (std::size_t index = 0; index < 64; ++index) {
                co_await store->advance_generations(keys);
                const auto snapshot = store->get_shared(std::nullopt, key_views).value();
                if (snapshot.generations_.at(0) != snapshot.generations_.at(1)) {
                    consistent = false;
                }
            }
        });
        return consistent;
    };
    auto concurrent = std::async(std::launch::async, writer);
    EXPECT_TRUE(writer());
    EXPECT_TRUE(concurrent.get());
    EXPECT_EQ(store->get_shared(std::nullopt, key_views).value().generations_, (std::vector<std::uint64_t>{128, 128}));
}

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, db_query_result_cache_redis_rejects_out_of_prefix_scan_before_delete) {
    using namespace ruvia;
    const auto commands = redis_client_test::with_scripted_redis({"*2\r\n$1\r\n0\r\n*2\r\n$4\r\nk*:a\r\n$4\r\nkx:b\r\n", ":0\r\n"}, [](redis_client& ready) -> task<void> {
        const auto store = make_redis_query_cache_store(ready.executor());
        co_await expect_failure(store->clear_prefix("k*:"), backend_error_code::protocol_error);
        co_await store->remove("missing");
    });
    ASSERT_EQ(commands.size(), 2U);
    EXPECT_EQ(commands.back(), (std::vector<std::string>{"DEL", "missing"}));
}

TEST(Ruvia, db_query_result_cache_redis_rejects_invalid_delete_counts) {
    using namespace ruvia;
    (void)redis_client_test::with_scripted_redis({":-1\r\n", ":3\r\n", "*2\r\n$1\r\n0\r\n*1\r\n$3\r\nkey\r\n", ":2\r\n", ":0\r\n"}, [](redis_client& ready) -> task<void> {
        const auto store = make_redis_query_cache_store(ready.executor());
        const std::vector<std::string> keys{"one", "two"};
        co_await expect_failure(store->remove("one"), backend_error_code::protocol_error);
        co_await expect_failure(store->remove_many(keys), backend_error_code::protocol_error);
        co_await expect_failure(store->clear_prefix("k"), backend_error_code::protocol_error);
        co_await store->remove("missing");
    });
}
#endif

#if defined(RUVIA_ENABLE_POSTGRESQL) && defined(RUVIA_ENABLE_REDIS)
TEST(Ruvia, db_query_result_cache_redis_store_faults_fencing_and_affinity) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;

    // 1. Corrupt payload fallback, oversized entry skipping, literal glob prefix clear, and script error classification.
    {
        redis_store_peer rp;
        rp.poison_reads("corrupt-opaque");
        peer_type dp(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"fresh"}}});
        run_with_redis_cache(rp, dp.config(), [](db_client& db, redis_executor&) -> task<void> {
            EXPECT_EQ(co_await read_many(db.executor()), (std::vector<std::string>{"fresh"}));
        }, {.ignore_errors_ = true});
    }
    {
        redis_store_peer rp;
        const std::string large(512, 'x'), larger(513, 'y');
        peer_type dp(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {large}}, {.rows_ = {larger}}, {.rows_ = {"small"}}});
        run_with_redis_cache(rp, dp.config(), [&](db_client& db, redis_executor& r) -> task<void> {
            const auto ex = db.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_sql_cached(ex, "large"), large);
            EXPECT_EQ(rp.key_count(), 0U);
            EXPECT_EQ(co_await read_sql_cached(ex, "large"), larger);
            EXPECT_EQ(co_await read_sql_cached(ex, "small"), "small");
            EXPECT_EQ(rp.key_count(), 1U);
            const auto store = make_redis_query_cache_store(r);
            EXPECT_EQ(store->backend_name(), "redis");
            constexpr std::string_view pfx = R"(tenant?[*]\:)";
            const std::string m = std::string(pfx) + "item";
            const std::string u = R"(tenantA[*]\:item)";
            EXPECT_TRUE(co_await store->compare_and_set(m, "m", cache_lifetime, {}, {}) && co_await store->compare_and_set(u, "u", cache_lifetime, {}, {}));
            EXPECT_FALSE(co_await store->compare_and_set(u, large, cache_lifetime, {}));
            stop_source stopped;
            const operation_options cancelled{.stop_token_ = stopped.token()};
            auto oversized = store->compare_and_set(u, large, cache_lifetime, {}, cancelled);
            stopped.request_stop();
            co_await expect_failure(std::move(oversized), backend_error_code::cancelled);
            co_await expect_failure(store->get(std::nullopt, {}, cancelled), backend_error_code::cancelled);
            const operation_options expired{.timeout_ = operation_timeout(std::chrono::steady_clock::now())};
            co_await expect_failure(store->advance_generations({}, expired), backend_error_code::timeout);
            co_await expect_failure(store->remove_many({}, expired), backend_error_code::timeout);
            const std::vector<std::string> expired_keys{u};
            co_await expect_failure(store->remove_many(expired_keys, expired), backend_error_code::timeout);
            co_await store->clear_prefix(std::string(pfx), {});
            const std::vector<std::string> counters{"records", "other"};
            co_await store->advance_generations({"records"});
            const auto miss = co_await store->get(m, counters);
            const auto hit = co_await store->get(u, counters);
            EXPECT_FALSE(miss.value_);
            EXPECT_TRUE(hit.value_ && *hit.value_ == "u");
            EXPECT_EQ(miss.generations_, (std::vector<std::uint64_t>{1, 0}));
            EXPECT_EQ(hit.generations_, miss.generations_);
        }, {}, std::size_t{256});
    }
    for (const auto& [rep, code] : {std::pair{"-ERR script rejected\r\n", backend_error_code::command_failed}, std::pair{"+OK\r\n", backend_error_code::protocol_error}, std::pair{":2\r\n", backend_error_code::protocol_error}}) {
        redis_store_peer rp{std::string(rep)};
        peer_type dp(peer_type::protocol::postgresql, false);
        run_with_redis_cache(rp, dp.config(), [&](db_client&, redis_executor& r) -> task<void> {
            const auto store = make_redis_query_cache_store(r);
            const std::vector<std::string> keys{"generation"};
            const std::vector<db_cache_generation_expectation> exp{{keys[0], 0}};
            try {
                co_await store->advance_generations(keys);
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), code);
            }
            try {
                (void)co_await store->compare_and_set("entry", "value", cache_lifetime, exp);
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), code);
            }
        });
    }

    {
        redis_store_peer rp;
        peer_type dp(peer_type::protocol::postgresql, false);
        run_with_redis_cache(rp, dp.config(), [&rp](db_client&, redis_executor& r) -> task<void> {
            const auto store = make_redis_query_cache_store(r);
            const std::vector<std::string> keys{"generation"};
            for (const auto* invalid : {"00", "01", "9223372036854775808"}) {
                rp.poison_reads(invalid);
                co_await expect_failure(store->get(std::nullopt, keys), backend_error_code::protocol_error);
            }
            rp.poison_reads("9223372036854775807");
            const auto snapshot = co_await store->get(std::nullopt, keys);
            EXPECT_EQ(snapshot.generations_, (std::vector<std::uint64_t>{9223372036854775807ULL}));
        });
    }

    // 2. Cross-client clear()/remove() reject stale cold fill via Redis generation fences; shutdown cancels the snapshot without closing Redis.
    for (const bool by_clear : {true, false}) {
        redis_store_peer rp;
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{{{.rows_ = {"stale"}, .deferred_ = true}, {.rows_ = {"fresh"}}}, {}});
        decltype(auto) io = test::new_test_io_context();
        worker_attachment att(io);
        redis_client rc(att.worker(), test::redis_peer_config(rp.port()));
        test::drive_backend_client(att, rc, [&](redis_client& connected) -> task<void> {
            db_client reader(att.worker(), peer.config(), connected.executor(), db_cache_config{});
            db_client inv(att.worker(), peer.config(), connected.executor(), db_cache_config{});
            auto r_run = [&](db_client&) -> task<void> {
                auto i_run = [&](db_client&) -> task<void> {
                    read_outcome before;
                    const auto db = reader.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                    task_group g(reader.worker());
                    g.spawn(by_clear ? read_sql_into(db, "same", before) : read_many_into(db, before));
                    co_await wait_until(reader.worker(), [&] {
                        return !peer.postgres_parses().empty();
                    });
                    const auto c = inv.executor().query_result_cache();
                    if (by_clear) {
                        co_await c.invalidate_tags("records");
                        co_await c.clear();
                    } else {
                        co_await c.remove(cache_id);
                    }
                    peer.release_replies();
                    co_await g.join();
                    EXPECT_EQ(before.value_, "stale");
                    if (by_clear) {
                        EXPECT_TRUE(co_await read_sql_cached(db, "same") == "fresh" && co_await read_sql_cached(db, "same") == "fresh");
                    } else {
                        EXPECT_TRUE(co_await read_many(db) == (std::vector<std::string>{"fresh"}) && co_await read_many(db) == (std::vector<std::string>{"fresh"}));
                    }
                };
                co_await test::exercise_backend_client(inv, i_run);
            };
            co_await test::exercise_backend_client(reader, r_run);
            if (by_clear) {
                peer_type idle(peer_type::protocol::postgresql, false);
                db_client cancelling(att.worker(), idle.config(), connected.executor(), db_cache_config{});
                auto c_run = [&](db_client& c) -> task<void> {
                    rp.stall_next_read([&c] {
                        c.request_stop();
                    });
                    try {
                        (void)co_await read_sql_cached(c.executor(), "cancel-cache");
                        ADD_FAILURE();
                    } catch (const db_error& e) {
                        EXPECT_TRUE(e.code() == backend_error_code::cancelled || e.code() == backend_error_code::closing);
                    }
                };
                co_await test::exercise_backend_client(cancelling, c_run);
                EXPECT_FALSE((co_await connected.executor().get("still-open")).has_value());
            }
        });
    }

    // 3. The last client reference can drop off-worker before or after worker cleanup.
    for (const bool await_shutdown : {false, true}) {
        redis_store_peer rp;
        worker_pool loops({.worker_count_ = 1});
        loops.start();
        auto loop = loops.worker(0);
        redis_client rc(loop, test::redis_peer_config(rp.port()));
        loop.submit([](redis_client& c) -> task<void> {
            co_await c.connect();
        }(rc))
            .take_value()
            .take_value();
        std::optional<redis_executor> off_exec;
        std::unique_ptr<db_client> unstarted;
        db_config dcfg{.driver_ = db_driver::postgresql, .host_ = "127.0.0.1", .port_ = port_number(5432), .username_ = "test", .database_ = "test"};
        loop.submit([](worker_ref l, redis_client& c, const db_config& cfg, std::optional<redis_executor>& oe, std::unique_ptr<db_client>& ud) -> task<void> {
            oe.emplace(c.executor());
            ud = std::make_unique<db_client>(l, cfg, *oe, db_cache_config{});
            co_return;
        }(loop, rc, dcfg, off_exec, unstarted))
            .take_value()
            .take_value();
        EXPECT_THROW((void)make_redis_query_cache_store(*off_exec), std::logic_error);
        if (await_shutdown) {
            loop.submit(unstarted->shutdown()).take_value().take_value();
        }
        unstarted.reset();
        loop.submit([](redis_client& c, std::optional<redis_executor>& oe) -> task<void> {
            EXPECT_FALSE((co_await oe->get("after-db-drop")).has_value());
            oe.reset();
            co_await c.shutdown();
        }(rc, off_exec))
            .take_value()
            .take_value();
        loops.request_stop();
        loops.join();
    }
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_result_cache_memory_table_stamp_tracks_global_but_isolates_literal_tags) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.rows_ = {"first"}}, {.column_ = "", .command_ = "CREATE VIEW"}, {.rows_ = {"second"}}, {.rows_ = {"third"}}});
    run_cached_client(peer.config(), make_memory_query_cache_store(), {.duration_ = cache_lifetime}, [](db_client& client) -> task<void> {
        const auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto cache = db.query_result_cache();
        EXPECT_EQ(co_await read_one(db), "first");
        co_await cache.invalidate_tags({"__GLOBAL__"});
        EXPECT_EQ(co_await read_one(db), "first");
        (void)co_await db.execute("CREATE VIEW probe AS SELECT 1 AS v");
        EXPECT_EQ(co_await read_one(db), "second");
        co_await cache.clear();
        EXPECT_EQ(co_await read_one(db), "third");
        co_await cache.remove({cache_id});
    });
}

TEST(Ruvia, db_query_result_cache_singleflight_and_remote_invalidation_races) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;

    // 1. Cancelled leader retires connection and waiter takes over; waiter timeout bounded & remove() detaches.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, {{.rows_ = {"abandoned"}, .deferred_ = true}, {.rows_ = {"taken over"}}});
        auto store = std::make_shared<memory_query_cache_store>();
        read_outcome leader, waiter;
        run_cached_client(peer.config(), store, db_cache_config{}, [&](db_client& db) -> task<void> {
            const auto ex = db.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            stop_source stop;
            task_group g(db.worker());
            g.spawn(read_sql_into(ex.with_options({.timeout_ = std::chrono::seconds(5), .stop_token_ = stop.token()}), "same", leader));
            g.spawn(read_sql_into(ex, "same", waiter));
            co_await wait_until(db.worker(), [&] {
                return peer.postgres_parses().size() == 1 && store->get_count_ >= 2;
            });
            stop.request_stop();
            co_await wait_until(db.worker(), [&] {
                return leader.done_;
            });
            peer.release_replies();
            co_await g.join();
        });
        EXPECT_TRUE(leader.error_ == backend_error_code::cancelled && waiter.value_ == "taken over" && peer.startups() == 2U);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"stale"}, .deferred_ = true}, {.rows_ = {"fresh"}}});
        auto store = std::make_shared<memory_query_cache_store>();
        read_outcome leader, timed_out, after;
        bool waiter_first = false;
        run_cached_client(peer.config(), store, db_cache_config{}, [&](db_client& db) -> task<void> {
            const auto ex = db.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            task_group g(db.worker());
            g.spawn(read_many_into(ex, leader));
            g.spawn(read_many_into(ex.with_options({.timeout_ = std::chrono::milliseconds(80)}), timed_out));
            co_await wait_until(db.worker(), [&] {
                return timed_out.done_;
            });
            waiter_first = !leader.done_;
            co_await ex.query_result_cache().remove(cache_id);
            g.spawn(read_many_into(ex, after));
            co_await wait_until(db.worker(), [&] {
                return store->get_count_ >= 3;
            });
            peer.release_replies();
            co_await g.join();
            EXPECT_EQ(co_await read_many(ex), (std::vector<std::string>{"fresh"}));
        });
        EXPECT_TRUE(waiter_first && timed_out.error_ == backend_error_code::timeout && leader.value_ == "stale" && after.value_ == "fresh");
    }

    // 2. Waiters respect remote invalidation across rejected CAS, oversized, missing snapshot, and delayed CAS reply.
    enum class path : std::uint8_t { rejected_cas,
        oversized,
        missing_snapshot,
        delayed_cas_reply };
    for (const auto mode : {path::rejected_cas, path::oversized, path::missing_snapshot, path::delayed_cas_reply}) {
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{{{.rows_ = {"old"}, .deferred_ = true}, {.rows_ = {"new"}}}, {}});
        decltype(auto) io = test::new_test_io_context();
        worker_attachment att(io);
        auto store = std::make_shared<memory_query_cache_store>(mode == path::oversized ? std::optional<std::size_t>(0) : std::nullopt);
        store->fail_next_generation_read_ = mode == path::missing_snapshot;
        db_client reader(att.worker(), peer.config(), store, db_cache_config{.ignore_errors_ = mode == path::missing_snapshot});
        db_client writer(att.worker(), peer.config(), store, db_cache_config{});
        test::drive_backend_client(att, reader, [&](db_client&) -> task<void> {
            auto run = [&](db_client&) -> task<void> {
                const auto db = reader.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                read_outcome leader, early, after_inv;
                stop_source rel_cas;
                bool cas_pending = false;
                auto hold_cas = [&]() -> task<void> {
                    cas_pending = true;
                    (void)co_await sleep_for(reader.worker(), std::chrono::seconds(5), rel_cas.token());
                };
                task_group g(reader.worker());
                g.spawn(read_many_into(db, leader));
                co_await wait_until(reader.worker(), [&] {
                    return !peer.postgres_parses().empty();
                });
                if (mode == path::delayed_cas_reply) {
                    g.spawn(read_many_into(db, early));
                    co_await wait_until(reader.worker(), [&] {
                        return store->get_count_ == 2;
                    });
                    store->after_next_cas_ = hold_cas;
                    peer.release_replies();
                    co_await wait_until(reader.worker(), [&] {
                        return cas_pending;
                    });
                } else if (mode == path::rejected_cas) {
                    store->before_next_set_ = hold_cas;
                }
                co_await writer.executor().query_result_cache().invalidate_tags("records");
                const auto gets = store->get_count_;
                g.spawn(read_many_into(db, after_inv));
                co_await wait_until(reader.worker(), [&] {
                    return store->get_count_ > gets;
                });
                if (mode != path::delayed_cas_reply) {
                    peer.release_replies();
                    if (mode == path::rejected_cas) {
                        co_await wait_until(reader.worker(), [&] {
                            return cas_pending;
                        });
                    }
                }
                rel_cas.request_stop();
                co_await g.join();
                EXPECT_TRUE(leader.value_ == "old" && after_inv.value_ == "new");
            };
            co_await test::exercise_backend_client(writer, run);
        });
    }
}

TEST(Ruvia, db_query_result_cache_postgresql_single_write_respects_server_commit) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    enum class outcome { wrong_query,
        wrong_exec,
        conversion_failure,
        batch_wrong,
        rejected,
        sync_rejected,
        lost_sync };
    for (const auto p : {outcome::wrong_query, outcome::wrong_exec, outcome::conversion_failure, outcome::batch_wrong, outcome::rejected, outcome::sync_rejected, outcome::lost_sync}) {
        constexpr std::string_view upd = "UPDATE records SET v = 'new'";
        peer_type::postgres_reply w{.column_ = "", .command_ = "UPDATE 1"};
        if (p == outcome::wrong_exec) {
            w.column_ = "v";
            w.rows_ = {"new"};
        } else if (p == outcome::conversion_failure) {
            // A malformed bytea result fails materialization after the write succeeds.
            w.column_ = "v";
            w.type_ = 17;
            w.rows_ = {"\\x0"};
        } else if (p == outcome::rejected || p == outcome::sync_rejected) {
            w.error_ = "fk";
            w.sql_state_ = "23503";
            w.sync_fails_ = p == outcome::sync_rejected;
        } else if (p == outcome::lost_sync) {
            w.disconnect_before_ready_ = true;
        }
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, {{.rows_ = {"old"}}, std::move(w), {.rows_ = {"new"}}});
        run_cached_client(peer.config(), [&](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            if (p == outcome::wrong_query) {
                EXPECT_THROW((void)co_await db.query(upd), std::invalid_argument);
            } else if (p == outcome::wrong_exec) {
                EXPECT_THROW((void)co_await db.execute("UPDATE records SET v = 'new' RETURNING v"), std::invalid_argument);
            } else if (p == outcome::conversion_failure) {
                try {
                    (void)co_await db.query("UPDATE records SET v = 'new' RETURNING v::bytea");
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.kind(), db_error_kind::protocol_mismatch);
                }
            } else if (p == outcome::batch_wrong) {
                EXPECT_THROW((void)co_await db.pipeline().query(upd).flush(), std::invalid_argument);
            } else {
                EXPECT_THROW((void)co_await db.execute(upd), db_error);
            }
            EXPECT_EQ(co_await read_one(db), (p == outcome::rejected || p == outcome::sync_rejected) ? "old" : "new");
        });
    }
}

TEST(Ruvia, db_query_result_cache_postgresql_inconsistent_transaction_completion) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const bool commit : {false, true}) {
        for (const bool wrong_tag : {false, true}) {
            std::vector<peer_type::postgres_reply> replies{
                {.rows_ = {"cached"}},
                {.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
                {.column_ = "", .command_ = "UPDATE 1", .status_ = 'T'},
                {.column_ = "", .command_ = wrong_tag ? "UPDATE 1" : (commit ? "COMMIT" : "ROLLBACK"), .status_ = wrong_tag ? 'I' : 'T'},
                {.rows_ = {"fresh"}},
            };
            peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::move(replies));
            run_cached_client(peer.config(), [commit](db_client& c) -> task<void> {
                const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                EXPECT_EQ(co_await read_one(db), "cached");
                co_await expect_failure(db.in_transaction([commit](db_transaction& tx) -> task<void> {
                    (void)co_await tx.execute("UPDATE records SET v = 'fresh'");
                    if (!commit) {
                        co_await tx.rollback();
                    }
                }),
                    backend_error_code::protocol_error);
                EXPECT_EQ(co_await read_one(db), commit ? "fresh" : "cached");
                if (!commit) {
                    const auto rows = co_await db.query("SELECT v FROM records");
                    EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").raw_text() == "fresh");
                }
            });
            EXPECT_EQ(peer.startups(), 2U);
        }
    }
}

TEST(Ruvia, db_query_result_cache_postgresql_idle_expiry_before_commit_preserves_cache) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, {
                                                                                                   {.rows_ = {"cached"}},
                                                                                                   {.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
                                                                                                   {.column_ = "", .command_ = "UPDATE 1", .status_ = 'T'},
                                                                                                   {.rows_ = {"uncached"}},
                                                                                               });
    run_cached_client(peer.config(), [](db_client& c) -> task<void> {
        const auto db = c.executor().with_options({.timeout_ = 5s});
        EXPECT_EQ(co_await read_one(db), "cached");
        const auto deadline = std::chrono::steady_clock::now() + 500ms;
        bool updated = false;
        try {
            co_await db.with_options({.timeout_ = operation_timeout(deadline)}).in_transaction([deadline, &updated](db_transaction& tx) -> task<void> {
                (void)co_await tx.execute("UPDATE records SET v = 'pending'");
                updated = true;
                EXPECT_EQ(co_await sleep_until(tx.worker(), deadline), sleep_status::elapsed);
            });
            ADD_FAILURE() << "expired transaction committed";
        } catch (const db_error& error) {
            EXPECT_TRUE(updated);
            EXPECT_EQ(error.code(), backend_error_code::timeout);
        }
        EXPECT_EQ(co_await read_one(db), "cached");
    });
}

TEST(Ruvia, db_query_result_cache_postgresql_cancelled_or_timed_out_write_invalidates) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const bool tx_commit : {false, true}) {
        std::vector<peer_type::postgres_reply> reps{{.rows_ = {"old"}}};
        if (tx_commit) {
            reps.insert(reps.end(), {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "UPDATE 1", .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT", .deferred_ = true, .ready_after_hold_ = true}});
        } else {
            reps.push_back({.column_ = "", .command_ = "UPDATE 1", .deferred_ = true, .ready_after_hold_ = true});
        }
        reps.push_back({.rows_ = {"new"}});
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::move(reps));
        run_cached_client(peer.config(), [&](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            if (!tx_commit) {
                stop_source stop;
                task_group w(c.worker());
                w.spawn([](worker_ref wr, peer_type& p, stop_source& s) -> task<void> {
                    co_await wait_until(wr, [&] {
                        return p.postgres_parses().size() == 2U;
                    });
                    s.request_stop();
                }(c.worker(), peer, stop));
                try {
                    (void)co_await db.with_options({.stop_token_ = stop.token()}).pipeline().execute("UPDATE records SET v = 'new'").flush();
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.code(), backend_error_code::cancelled);
                }
                co_await w.join();
            } else {
                try {
                    co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                        (void)co_await tx.execute("UPDATE records SET v = 'new'");
                        co_await tx.commit({.timeout_ = operation_timeout(std::chrono::steady_clock::now() + std::chrono::milliseconds(80))});
                    });
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.code(), backend_error_code::timeout);
                }
            }
            peer.release_replies();
            EXPECT_EQ(co_await read_one(db), "new");
        });
    }
}

TEST(Ruvia, db_query_result_cache_postgresql_raw_commit_inside_transaction_invalidates_writes_after_drop) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const bool autocommit : {false, true}) {
        std::vector<peer_type::postgres_reply> replies{
            {.rows_ = {"old"}},
            {.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
            {.column_ = "", .command_ = "UPDATE 1", .status_ = autocommit ? 'I' : 'T'},
            {.column_ = "", .command_ = "COMMIT", .status_ = 'I'},
            {.column_ = "", .command_ = "ROLLBACK", .status_ = 'I'},
            {.rows_ = {"new"}},
        };
        if (autocommit) {
            std::swap(replies[2], replies[3]);
        }
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        run_cached_client(peer.config(), [autocommit](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            co_await db.in_transaction([autocommit](db_transaction& tx) -> task<void> {
                if (autocommit) {
                    (void)co_await tx.execute("COMMIT");
                }
                (void)co_await tx.execute("UPDATE records SET v = 'new'");
                if (!autocommit) {
                    (void)co_await tx.execute("COMMIT");
                }
                co_await tx.rollback();
            });
            EXPECT_EQ(co_await read_one(db), "new");
        });
    }
}

TEST(Ruvia, db_query_result_cache_store_tags_cte_drain_and_decimal_roundtrip) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;

    // 1. Null store rejected; shapes, coalescing, oversized skip, explicit tags, CTE base tables, cold invalidation, error policy, binary decimal.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"first"}}, {.rows_ = {"coalesced"}, .deferred_ = true}, {.rows_ = {std::string(128, 'z')}}, {.rows_ = {"uncached"}}, {.rows_ = {"tagged"}}, {.column_ = "count", .rows_ = {"4"}}, {.rows_ = {"refreshed"}}, {.column_ = "count", .rows_ = {"5"}}, {.rows_ = {"ambig"}}, {.rows_ = {"cte0"}}, {.rows_ = {"cte1"}}, {.column_ = "", .command_ = "TRUNCATE TABLE"}, {.rows_ = {"cte2"}}, {.rows_ = {"warm"}}, {.rows_ = {"tag"}}, {.rows_ = {"rm"}}, {.column_ = "", .command_ = "UPDATE 1"}, {.column_ = "amount", .type_ = 1700, .rows_ = {"-12345678901234567890.12345678", "0.0000", "42"}}});
        {
            decltype(auto) io = test::new_test_io_context();
            worker_attachment att(io);
            EXPECT_THROW((void)db_client(att.worker(), peer.config(), std::shared_ptr<db_query_cache_store>{}, db_cache_config{}), std::invalid_argument);
        }
        auto store = std::make_shared<memory_query_cache_store>();
        run_cached_client(peer.config(), store, db_cache_config{.ignore_errors_ = true}, [&](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_TRUE(co_await read_many(db) == (std::vector<std::string>{"first"}) && co_await read_many(db) == (std::vector<std::string>{"first"}));
            stop_source stopped;
            stopped.request_stop();
            read_outcome cancel;
            co_await read_many_into(db.with_options({.stop_token_ = stopped.token()}), cancel);
            EXPECT_EQ(cancel.error_, backend_error_code::cancelled);
            constexpr std::span<const std::string_view> empty;
            const auto cancelled = db.with_options({.stop_token_ = stopped.token()}).query_result_cache();
            const auto expired = db.with_options({.timeout_ = operation_timeout(std::chrono::steady_clock::now())}).query_result_cache();
            co_await expect_failure(cancelled.remove(empty), backend_error_code::cancelled);
            co_await expect_failure(cancelled.invalidate_tags(empty), backend_error_code::cancelled);
            co_await expect_failure(cancelled.invalidate_tags(""), backend_error_code::cancelled);
            co_await expect_failure(expired.remove(empty), backend_error_code::timeout);
            co_await expect_failure(expired.invalidate_tags(empty), backend_error_code::timeout);
            co_await expect_failure(expired.invalidate_tags("", ""), backend_error_code::timeout);
            const auto removes = store->remove_count_;
            store->before_next_advance_ = [](const operation_options&) {
                ADD_FAILURE() << "empty tags reached the store";
            };
            co_await db.query_result_cache().remove(empty);
            co_await db.query_result_cache().invalidate_tags(empty);
            co_await db.query_result_cache().invalidate_tags("");
            store->before_next_advance_ = {};
            EXPECT_EQ(store->remove_count_, removes);

            store->max_entry_bytes_ = 0;
            const auto sb = store->set_count_, gb = store->get_count_;
            std::array<read_outcome, 3> out;
            task_group g(c.worker());
            for (auto& o : out) {
                g.spawn(read_sql_into(db, "coalesce", o));
            }
            co_await wait_until(c.worker(), [&] {
                return store->get_count_ >= gb + 3 && peer.postgres_parses().size() == 2;
            });
            peer.release_replies();
            co_await g.join();
            EXPECT_TRUE(out[0].value_ == "coalesced" && out[2].value_ == "coalesced" && store->set_count_ == sb);
            store->max_entry_bytes_ = 64;
            EXPECT_TRUE(co_await read_sql_cached(db, "big") == std::string(128, 'z') && store->set_count_ == sb && co_await read_sql_cached(db, "big") == "uncached");
            store->max_entry_bytes_.reset();

            auto run_tag = [&](std::string_view ev, std::uint64_t en) -> task<void> {
                std::string tag = "Dashboard";
                const std::string_view tags[]{tag, tag, ""};
                auto b = db.with_cache({.id_ = cache_id, .duration_ = cache_lifetime, .tags_ = tags}).repository<record>().query_builder();
                tag[0] = 'X';
                const auto [rows, total] = co_await b.get_many_and_count();
                EXPECT_TRUE(rows.size() == 1U && std::string_view(rows[0].get<"v">()) == ev && total == en);
            };
            co_await db.query_result_cache().clear();
            co_await run_tag("tagged", 4);
            co_await db.query_result_cache().invalidate_tags("unrelated");
            co_await run_tag("tagged", 4);
            co_await db.query_result_cache().invalidate_tags("dashboard");
            co_await run_tag("refreshed", 5);

            const auto sba = store->set_count_;
            db_query ambig;
            constexpr std::array etags{std::string_view{"records"}};
            ambig.select(db_expr::raw_sql("U&'uncacheable'")).from("records");
            EXPECT_TRUE((co_await db.with_cache({.id_ = "ambig", .duration_ = cache_lifetime, .tags_ = etags}).query(ambig)).size() == 1U && store->set_count_ == sba);

            db_query body, next;
            pg_query cte;
            body.select(db_selection::star()).from("records");
            next.select(db_selection::star()).from("seed");
            const borrowed_text cols[]{"v"};
            cte.with("seed", body, {.materialization_ = pg_materialization::not_materialized, .columns_ = cols}).with("branch", next).select(db_selection::star()).from("branch");
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.duration_ = cache_lifetime}).query(cte)), "cte0");
            co_await db.query_result_cache().invalidate_tags("seed", "branch");
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.duration_ = cache_lifetime}).query(cte)), "cte0");
            co_await db.query_result_cache().invalidate_tags("records");
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.duration_ = cache_lifetime}).query(cte)), "cte1");
            (void)co_await db.execute("TRUNCATE TABLE ONLY archived, ONLY public.records");
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.duration_ = cache_lifetime}).query(cte)), "cte2");

            EXPECT_EQ(co_await read_one(db), "warm");
            auto mk = [&](bool by_tag) {
                std::string nm(by_tag ? "ReCoRdS" : cache_id);
                const std::string_view vs[]{"unrelated", nm};
                return by_tag ? db.query_result_cache().invalidate_tags(std::span(vs)) : db.query_result_cache().remove(std::string("unrelated"), nm);
            };
            auto tt = mk(true), rt = mk(false);
            EXPECT_EQ(co_await read_one(db), "warm");
            co_await std::move(tt);
            EXPECT_EQ(co_await read_one(db), "tag");
            co_await std::move(rt);
            EXPECT_EQ(co_await read_one(db), "rm");

            const auto rb = store->remove_count_;
            store->before_next_remove_ = [w = c.worker()]() -> task<void> {
                (void)co_await sleep_for(w, std::chrono::milliseconds(40));
            };
            EXPECT_THROW(co_await c.executor().with_options({.timeout_ = std::chrono::milliseconds(15)}).query_result_cache().remove(cache_id), db_error);
            EXPECT_EQ(store->remove_count_, rb + 1U);
            store->before_next_advance_ = [](const operation_options&) {
                throw std::runtime_error("down");
            };
            EXPECT_THROW(co_await db.query_result_cache().invalidate_tags("records"), std::runtime_error);
            store->before_next_advance_ = [](const operation_options&) {
                throw std::runtime_error("down");
            };
            (void)co_await db.execute("UPDATE records SET v = 'new'");

            db_query dq;
            dq.select(db_expr::column("amount")).from("ledger");
            for (int pass = 0; pass < 2; ++pass) {
                const auto rows = co_await db.with_cache({.id_ = "dec", .duration_ = cache_lifetime}).query(dq);
                EXPECT_TRUE(rows.size() == 3U && rows[0][0].type() == db_value_type::decimal && rows[0][0].as<decimal>() == decimal("-12345678901234567890.12345678") && rows[1][0].as<std::string>() == "0.0000" && rows[2][0].as<decimal>() == decimal("42"));
            }
        });
    }

    // 2. Pending store writes drain on clear/remove; committed writes ignore stop token; dependency-indexed fills isolate unrelated tables.
    for (const bool clear : {false, true}) {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"stale"}, .deferred_ = true}, {.rows_ = {"fresh"}}});
        auto store = std::make_shared<memory_query_cache_store>();
        run_cached_client(peer.config(), store, db_cache_config{}, [&](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            stop_source rel, sw;
            bool writing = false, inv = false;
            store->before_next_set_ = [&]() -> task<void> {
                writing = true;
                (void)co_await sleep_for(c.worker(), std::chrono::seconds(5), rel.token());
            };
            read_outcome before, waiter;
            task_group g(c.worker());
            g.spawn(read_many_into(db, before));
            co_await wait_until(c.worker(), [&] {
                return peer.postgres_parses().size() == 1;
            });
            (void)db.query_result_cache().remove(cache_id);
            (void)db.query_result_cache().clear();
            if (clear) {
                const auto gb = store->get_count_;
                g.spawn(read_many_into(db.with_options({.stop_token_ = sw.token()}), waiter));
                co_await wait_until(c.worker(), [&] {
                    return store->get_count_ > gb;
                });
            }
            peer.release_replies();
            co_await wait_until(c.worker(), [&] {
                return writing;
            });
            g.spawn([](db_executor ex, bool do_clr, bool& f) -> task<void> {
                f = true;
                if (do_clr) {
                    co_await ex.query_result_cache().clear();
                } else {
                    co_await ex.query_result_cache().remove(cache_id);
                }
            }(db, clear, inv));
            co_await wait_until(c.worker(), [&] {
                return inv;
            });
            if (clear) {
                sw.request_stop();
                co_await wait_until(c.worker(), [&] {
                    return waiter.done_;
                });
                EXPECT_EQ(waiter.error_, backend_error_code::cancelled);
            }
            rel.request_stop();
            co_await g.join();
            EXPECT_TRUE(before.value_ == "stale" && co_await read_many(db) == (std::vector<std::string>{"fresh"}));
        });
    }
    for (int route : {0, 1, 2}) {
        const bool tx = route == 2;
        std::vector<peer_type::postgres_reply> reps{{.rows_ = {"old"}}};
        if (tx) {
            reps.push_back({.column_ = "", .command_ = "BEGIN", .status_ = 'T'});
        }
        reps.push_back(route == 0 ? peer_type::postgres_reply{.column_ = "", .command_ = "UPDATE 1"} : peer_type::postgres_reply{.rows_ = {"new"}, .command_ = "INSERT 0 1", .status_ = tx ? 'T' : 'I'});
        if (tx) {
            reps.push_back({.column_ = "", .command_ = "COMMIT"});
        }
        reps.push_back({.rows_ = {"new"}});
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(reps));
        auto store = std::make_shared<memory_query_cache_store>();
        run_cached_client(peer.config(), store, db_cache_config{}, [&](db_client& c) -> task<void> {
            const auto db = c.executor();
            EXPECT_EQ(co_await read_one(db), "old");
            stop_source stop;
            const auto wr = db.with_options({.stop_token_ = stop.token()});
            store->before_next_advance_ = [&](const operation_options& opts) {
                stop.request_stop();
                EXPECT_TRUE(opts.timeout_.has_value());
                if (opts.stop_token_.stop_requested()) {
                    throw db_error(backend_error_code::cancelled, db_driver::postgresql, "cancelled");
                }
            };
            if (route == 0) {
                (void)co_await wr.execute("UPDATE records SET v = 'new'");
            } else if (route == 1) {
                record row;
                row.set<"v">("new");
                (void)co_await wr.repository<record>().insert_builder(row).returning().get_many();
            } else {
                co_await wr.in_transaction([&](db_transaction& t) -> task<void> {
                    (void)co_await t.pipeline().query("INSERT INTO records (v) VALUES ('new') RETURNING v").flush();
                    EXPECT_EQ(co_await read_one(db), "old");
                });
            }
            EXPECT_EQ(co_await read_one(db), "new");
        });
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"a"}, .deferred_ = true}, {.rows_ = {"b"}, .deferred_ = true}, {.rows_ = {"fresh"}}}, 2);
        auto cfg = peer.config();
        cfg.pool_size_per_worker_ = 2;
        auto store = std::make_shared<memory_query_cache_store>();
        run_cached_client(cfg, store, db_cache_config{}, [&](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            db_query oq;
            oq.select(db_expr::column("v")).from("other_records");
            read_outcome r1, r2, ol;
            task_group g(c.worker());
            g.spawn(read_many_into(db, r1));
            g.spawn(read_many_into(db, r2));
            co_await wait_until(c.worker(), [&] {
                return peer.postgres_parses().size() == 1U && store->get_count_ >= 1U;
            });
            g.spawn([](db_executor ex, const db_query& q, read_outcome& o) -> task<void> {
                o.value_ = first_cell_str(co_await ex.with_cache({.duration_ = cache_lifetime}).query(q));
                o.done_ = true;
            }(db, oq, ol));
            co_await wait_until(c.worker(), [&] {
                return peer.postgres_parses().size() == 2U && store->get_count_ >= 2U;
            });
            co_await db.query_result_cache().remove(std::span<const std::string_view>{});
            co_await db.query_result_cache().invalidate_tags("");
            co_await db.query_result_cache().invalidate_tags("other_records");
            peer.release_replies();
            co_await g.join();
            // Both connections resume together. Only the coalesced readers
            // share a result; only their table should retain it in the cache.
            const std::array<std::string_view, 2> initial{r1.value_, ol.value_};
            EXPECT_TRUE(std::ranges::is_permutation(initial, std::array<std::string_view, 2>{"a", "b"}));
            EXPECT_EQ(r2.value_, r1.value_);
            EXPECT_EQ(co_await read_many(db), std::vector{r1.value_});
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.duration_ = cache_lifetime}).query(oq)), "fresh");
        });
    }
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_query_result_cache_mariadb_timestamp_writes_and_batches) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    const auto make_cfg = [](peer_type& p) {
        auto c = p.config(db_driver::mariadb);
        c.statement_policy_ = db_statement_policy::unnamed_one_shot;
        return c;
    };

    // 1. Binary TIMESTAMP precision survives cache round-trip; single write error vs dropped reply.
    {
        const std::string midnight("\x04\xe8\x07\x04\x12", 5);
        peer_type peer(std::vector<peer_type::maria_reply>{{.columns_ = {{.name_ = "whole", .type_ = 7}, {.name_ = "fractional", .type_ = 7, .decimals_ = 4}}, .binary_rows_ = {{midnight, midnight}}}}, peer_type::after_startup::idle);
        run_cached_client(peer.config(db_driver::mariadb), [](db_client& c) -> task<void> {
            db_query q;
            q.select(db_selection::star()).from("records").where(db_column<record, "v">() == "key");
            for (int pass = 0; pass < 2; ++pass) {
                const auto rows = co_await c.executor().with_cache({.duration_ = cache_lifetime}).query(q);
                EXPECT_TRUE(rows.size() == 1U && rows.front().at("whole").as<std::string>() == "2024-04-18T00:00:00Z" && rows.front().at("fractional").as<std::string>() == "2024-04-18T00:00:00.0000Z");
            }
        });
    }
    for (const bool lost : {false, true}) {
        peer_type::maria_reply w{.column_ = "", .drop_ = lost};
        if (!lost) {
            w.error_ = "unknown column";
            w.code_ = 1054;
            w.sql_state_ = "42S22";
            w.prepare_fails_ = true;
        }
        peer_type peer({{.rows_ = {"old"}}, std::move(w), {.rows_ = {"fresh"}}}, peer_type::after_startup::reaccept);
        run_cached_client(make_cfg(peer), [lost](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            try {
                (void)co_await db.execute("UPDATE records SET v = ?", "new");
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), lost ? backend_error_code::io_error : backend_error_code::command_failed);
            }
            EXPECT_EQ(co_await read_one(db), lost ? "fresh" : "old");
        });
    }

    // 2. Failed pipeline invalidates later write; recovered tx batch invalidates on commit only; batched DDL implicit commit survives rollback.
    {
        peer_type peer({{.rows_ = {"old"}}, {.error_ = "missing", .code_ = 1146, .sql_state_ = "42S02", .batch_ = 2}, {.column_ = "", .affected_rows_ = 1}, {.rows_ = {"new"}}}, peer_type::after_startup::idle);
        run_cached_client(make_cfg(peer), [](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            EXPECT_THROW((void)co_await db.pipeline().query("SELECT v FROM missing").execute("UPDATE records SET v = 'new'").flush(), db_error);
            EXPECT_EQ(co_await read_one(db), "new");
        });
    }
    for (const bool commit : {false, true}) {
        std::vector<peer_type::maria_reply> reps{{.rows_ = {"old"}}, {.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 3}, {.column_ = "", .affected_rows_ = 1, .status_ = 3, .batch_ = 2}, {.error_ = "missing"}, {.rows_ = {"1"}, .status_ = 3}, {.column_ = ""}};
        if (commit) {
            reps.push_back({.rows_ = {"new"}});
        }
        peer_type peer(std::move(reps), peer_type::after_startup::idle);
        run_cached_client(make_cfg(peer), [commit](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("recovery");
                EXPECT_THROW((void)co_await tx.pipeline().execute("UPDATE records SET v = 'new'").query("SELECT v FROM missing").flush(), db_error);
                EXPECT_EQ(co_await read_one(db), "old");
                if (!commit) {
                    co_await tx.rollback();
                }
            });
            EXPECT_EQ(co_await read_one(db), commit ? "new" : "old");
        });
    }
    {
        peer_type peer({{.rows_ = {"old"}}, {.column_ = "", .status_ = 3}, {.column_ = "", .affected_rows_ = 1, .status_ = 3, .batch_ = 2}, {.error_ = "DDL rejected"}, {.column_ = ""}, {.rows_ = {"new"}}}, peer_type::after_startup::idle);
        run_cached_client(make_cfg(peer), [](db_client& c) -> task<void> {
            const auto db = c.executor();
            EXPECT_EQ(co_await read_one(db), "old");
            co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                EXPECT_THROW((void)co_await tx.pipeline().execute("UPDATE records SET v = 'new'").execute("ALTER TABLE other ADD COLUMN n INT").flush(), db_error);
                if (tx.active()) {
                    co_await tx.rollback();
                }
            });
            EXPECT_EQ(co_await read_one(db), "new");
        });
    }
}
#endif

TEST(Ruvia, db_query_result_cache_sql_lexer_invalidates_affected_tables) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    {
        const std::array<std::string_view, 9> non_inv{
            "UPDATE app.public.other SET v = 'unrelated'",
            "INSERT INTO public.other (v) VALUES ('unrelated')",
            "CREATE TABLE unrelated (v TEXT)",
            "SELECT v FROM other WHERE v = 'INTO'",
            "SELECT /* INTO records */ v FROM other",
            R"(SELECT "into" FROM other)",
            "SELECT o.into FROM other o",
            "SELECT * INTO unrelated_archive FROM other",
            "DELETE FROM other USING records WHERE other.id = records.id",
        };
        const std::array<std::string_view, 15> pg_writes{
            "UPDATE ONLY add.records SET v = 'qualified'",
            "INSERT INTO public.records (v) VALUES ('added')",
            R"(UPDATE app.public."records" SET v = 'qualified')",
            "/* /* */ SELECT */ UPDATE records SET v = 'v1'",
            "SELECT '\\'; UPDATE records SET v = 'v2'",
            "ALTER TABLE ONLY other RENAME TO records",
            "ALTER TABLE other INHERIT public.records",
            "ALTER TABLE other NO INHERIT records",
            "DROP TABLE IF EXISTS other, records",
            "COPY records FROM STDIN",
            R"(UPDATE U&"\0072ecords" SET v = 'pg_unicode')",
            "SELECT * INTO records FROM other",
            "SELECT v INTO UNLOGGED TABLE public.records FROM other",
            "WITH src AS (SELECT v FROM other) SELECT v INTO records FROM src",
            "SELECT * INTO",
        };
        std::vector<peer_type::postgres_reply> reps{{.rows_ = {"v0"}}};
        reps.insert(reps.end(), non_inv.size(), {.column_ = "", .command_ = "OK"});
        for (std::size_t i = 0; i < pg_writes.size(); ++i) {
            reps.push_back({.column_ = "", .command_ = "OK"});
            reps.push_back({.rows_ = {"v" + std::to_string(i + 1)}});
        }
        reps.insert(reps.end(), {{.rows_ = {"u_old"}}, {.column_ = "", .command_ = "UPDATE 1"}, {.rows_ = {"u_new"}}, {.rows_ = {"q_old"}}, {.rows_ = {"q_new"}}});
        reps.insert(reps.end(), {{.rows_ = {"before"}}, {.column_ = "", .command_ = "UPDATE 1"}, {.rows_ = {"updated"}}, {.column_ = "", .command_ = "INSERT 0 1"}, {.rows_ = {"inserted"}}});
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(reps));
        run_cached_client(peer.config(), [&](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "v0");
            for (const auto sql : non_inv) {
                (void)co_await db.execute(sql);
                EXPECT_EQ(co_await read_one(db), "v0") << sql;
            }
            for (std::size_t i = 0; i < pg_writes.size(); ++i) {
                (void)co_await db.execute(pg_writes[i]);
                EXPECT_EQ(co_await read_one(db), "v" + std::to_string(i + 1)) << pg_writes[i];
            }
            db_query uq, qq;
            uq.select(db_expr::raw_sql("(SELECT v FROM 用户 LIMIT 1)"));
            qq.select(db_expr::column("v")).from("my\"tbl");
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.id_ = "utf8-tbl"}).query(uq)), "u_old");
            (void)co_await db.execute("UPDATE \"用户\" SET v = 'u_new'");
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.id_ = "utf8-tbl"}).query(uq)), "u_new");
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.id_ = "doubled-quote"}).query(qq)), "q_old");
            co_await db.query_result_cache().invalidate_tags("my\"tbl");
            EXPECT_EQ(first_cell_str(co_await db.with_cache({.id_ = "doubled-quote"}).query(qq)), "q_new");
            db_query named_like_modifier;
            named_like_modifier.select(db_expr::column("v")).from("ignore");
            const auto reads = db.with_cache({});
            EXPECT_EQ(first_cell_str(co_await reads.query(named_like_modifier)), "before");
            (void)co_await db.execute("UPDATE ignore AS t SET v = 'updated'");
            EXPECT_EQ(first_cell_str(co_await reads.query(named_like_modifier)), "updated");
            (void)co_await db.execute("INSERT INTO ignore SELECT 'inserted'");
            EXPECT_EQ(first_cell_str(co_await reads.query(named_like_modifier)), "inserted");
        });
    }
#endif
#ifdef RUVIA_ENABLE_MARIADB
    {
        const std::array<std::string_view, 13> maria_writes{
            "SET STATEMENT max_statement_time=1 FOR UPDATE records SET v = 'wrapped'",
            "SET STATEMENT optimizer_switch='mrr=on' /* FOR */ FOR DELETE FROM records",
            "# leading comment\nUPDATE records SET v = 'm1'",
            "/*!100000 UPDATE records SET v = 'm2' */",
            "/*M!100000 UPDATE records SET v = 'm3' */",
            "RENAME TABLE records TO records_archive",
            "ALTER TABLE records_archive RENAME records",
            "UPDATE other o JOIN records r ON o.id = r.id SET r.v = 'm5'",
            "UPDATE other o JOIN seed s ON o.set = s.id JOIN records r ON o.id = r.id SET r.v = 'm6'",
            "DELETE r FROM other o JOIN seed s ON o.order = s.id JOIN records r ON o.id = r.id",
            "UPDATE other o JOIN (seed s, records r) ON o.id = r.id AND s.id = r.id SET r.v = 'nested'",
            "DELETE r FROM other o JOIN records r ON o.id = r.id",
            "DELETE FROM other USING other JOIN records ON other.id = records.id",
        };
        std::vector<peer_type::maria_reply> reps{{.rows_ = {"m0"}}};
        for (std::size_t i = 0; i < maria_writes.size(); ++i) {
            reps.push_back({.column_ = "", .affected_rows_ = 1});
            reps.push_back({.rows_ = {"m" + std::to_string(i + 1)}});
        }
        reps.insert(reps.end(), {{.rows_ = {"before"}}, {.column_ = "", .affected_rows_ = 1}, {.rows_ = {"updated"}}, {.column_ = "", .affected_rows_ = 1}, {.rows_ = {"updated again"}}});
        peer_type peer(std::move(reps), peer_type::after_startup::idle);
        auto cfg = peer.config(db_driver::mariadb);
        cfg.statement_policy_ = db_statement_policy::unnamed_one_shot;
        run_cached_client(cfg, [&](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "m0");
            for (std::size_t i = 0; i < maria_writes.size(); ++i) {
                (void)co_await db.execute(maria_writes[i]);
                EXPECT_EQ(co_await read_one(db), "m" + std::to_string(i + 1)) << maria_writes[i];
            }
            db_query named_like_modifiers;
            named_like_modifiers.select(db_expr::raw_sql("(SELECT o.v FROM only o JOIN lateral l ON o.id = l.id LIMIT 1)"));
            const auto reads = db.with_cache({});
            EXPECT_EQ(first_cell_str(co_await reads.query(named_like_modifiers)), "before");
            (void)co_await db.execute("UPDATE only t SET t.v = 'updated'");
            EXPECT_EQ(first_cell_str(co_await reads.query(named_like_modifiers)), "updated");
            (void)co_await db.execute("UPDATE lateral SET id = id + 1");
            EXPECT_EQ(first_cell_str(co_await reads.query(named_like_modifiers)), "updated again");
        });
    }
#endif
}

class borrowed_fallback_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto group = r.group("/borrowed-fallback");
        group.get("/borrowed", &borrowed_fallback_controller::query_borrowed);
        group.get("/default", &borrowed_fallback_controller::query_default);
        group.get("/analytics", &borrowed_fallback_controller::query_analytics);
        group.get("/missing", &borrowed_fallback_controller::query_missing);
    }

private:
    ruvia::task<ruvia::http_response> query_borrowed(ruvia::buffered_context& c) {
        co_return ruvia::response::text(first_cell_str(co_await ruvia::db(c, "borrowed").query("SELECT v FROM records")));
    }
    ruvia::task<ruvia::http_response> query_default(ruvia::buffered_context& c) {
        co_return ruvia::response::text(first_cell_str(co_await ruvia::db(c).query("SELECT v FROM records")));
    }
    ruvia::task<ruvia::http_response> query_analytics(ruvia::buffered_context& c) {
        co_return ruvia::response::text(first_cell_str(co_await ruvia::db(c, "analytics").query("SELECT v FROM records")));
    }
    ruvia::task<ruvia::http_response> query_missing(ruvia::buffered_context& c) {
        try {
            (void)ruvia::db(c, "missing");
            co_return ruvia::response::text("unexpected");
        } catch (const ruvia::db_error& e) {
            co_return ruvia::response::text(e.code() == ruvia::backend_error_code::not_configured ? "not_configured" : "wrong");
        }
    }
};

TEST(Ruvia, borrowed_client_overlay_falls_back_to_host_db_capability) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type p1(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"host-default"}}});
    peer_type p2(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"host-named"}}});
    peer_type p3(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"borrowed-custom"}}});
    const auto c1 = p1.config(), c2 = p2.config(), c3 = p3.config();
#else
    peer_type p1({{.rows_ = {"host-default"}}}, peer_type::after_startup::idle), p2({{.rows_ = {"host-named"}}}, peer_type::after_startup::idle), p3({{.rows_ = {"borrowed-custom"}}}, peer_type::after_startup::idle);
    const auto c1 = p1.config(db_driver::mariadb), c2 = p2.config(db_driver::mariadb), c3 = p3.config(db_driver::mariadb);
#endif
    worker_pool pool({.worker_count_ = 1});
    auto loop = pool.worker(0);
    db_client borrowed(loop, c3);
    pool.start();
    loop.submit(borrowed.connect()).take_value().take_value();
    {
        test_app app(loop);
        app.install(use_db(c1)).install(use_db(db_registration_config{.alias_ = "analytics", .config_ = c2})).install(bind_client(borrowed, "borrowed")).controller<borrowed_fallback_controller>();
        for (const auto& [path, exp] : {std::pair{"/borrowed-fallback/borrowed", "borrowed-custom"}, std::pair{"/borrowed-fallback/default", "host-default"}, std::pair{"/borrowed-fallback/analytics", "host-named"}, std::pair{"/borrowed-fallback/missing", "not_configured"}}) {
            const auto resp = app.dispatch(test_request::get(path));
            EXPECT_EQ(resp.body(), exp) << path;
        }
    }
    loop.submit(borrowed.shutdown()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, db_query_result_cache_memory_bounds_generation_keys_monotonically) {
    using namespace ruvia;
    test::run_on_loop([](const worker_ref&) -> task<void> {
        const auto store = make_memory_query_cache_store({.capacity_ = 16, .shard_count_ = 1, .max_generation_keys_ = 2});
        EXPECT_TRUE(co_await store->compare_and_set("k1", "v1", cache_lifetime, {{"g1", 0}}));
        co_await store->advance_generations({"g1"});
        co_await store->advance_generations({"g2"});
        // At cap (2 keys): g1=1, g2=1, g3=0. Adding a 3rd key triggers monotonic rollover to floor_epoch=2.
        const auto before = co_await store->get("k1", {"g1", "g2", "g3"});
        EXPECT_EQ(before.generations_, (std::vector<std::uint64_t>{1, 1, 0}));
        co_await store->advance_generations({"g3"});
        const auto after = co_await store->get("k1", {"g1", "g2", "g3"});
        EXPECT_EQ(after.generations_, (std::vector<std::uint64_t>{2, 2, 2}));
        // Stale CAS using pre-rollover generation fails; fresh CAS at floor_epoch=2 succeeds.
        EXPECT_FALSE(co_await store->compare_and_set("k2", "stale", cache_lifetime, {{"g1", 1}}));
        EXPECT_TRUE(co_await store->compare_and_set("k2", "fresh", cache_lifetime, {{"g1", 2}, {"g3", 2}}));

        // Mix existing and new keys above a nonzero floor. The next rollover
        // must exceed even a peak that isn't part of the triggering batch.
        co_await store->advance_generations({"g1"});
        co_await store->advance_generations({"g1", "g2", "g1"});
        const auto mixed = co_await store->get("k2", {"g1", "g2", "g3"});
        EXPECT_EQ(mixed.generations_, (std::vector<std::uint64_t>{5, 3, 2}));
        co_await store->advance_generations({"g3"});
        EXPECT_FALSE(co_await store->compare_and_set("k2", "stale", cache_lifetime, {{"g1", 5}}));
        EXPECT_EQ((co_await store->get("k2", {"g1", "g2", "g3"})).generations_, (std::vector<std::uint64_t>{6, 6, 6}));
    });
}

TEST(Ruvia, db_query_result_cache_table_shorthand_and_table_functions_fail_closed) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    for (const auto condition : {"EXISTS (TABLE records)", "EXISTS (TABLE app.public.records)", "EXISTS (SELECT 1 FROM other AS set, records)"}) {
        // Shorthand and comma-separated sources both depend on records.
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {
                                                                                                   {.rows_ = {"v1"}},
                                                                                                   {.column_ = "", .command_ = "UPDATE 1"},
                                                                                                   {.rows_ = {"v2"}},
                                                                                               });
        run_cached_client(peer.config(), [condition](db_client& db) -> task<void> {
            const auto ex = db.executor();
            db_query q;
            q.select(db_expr::raw_sql("v")).from("seed").where(db_expr::raw_sql(condition));
            const auto r1 = co_await ex.with_cache({}).query(q);
            EXPECT_EQ(first_cell_str(r1), "v1");
            const auto r2 = co_await ex.with_cache({}).query(q);
            EXPECT_EQ(first_cell_str(r2), "v1");
            (void)co_await ex.execute("UPDATE records SET v = 'v2'");
            const auto r3 = co_await ex.with_cache({}).query(q);
            EXPECT_EQ(first_cell_str(r3), "v2");
        });
    }
    {
        // Table-valued functions (`FROM fn(...)` and `FROM schema.fn(...)`) fail closed and bypass cache.
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {
                                                                                                   {.rows_ = {"f1"}},
                                                                                                   {.rows_ = {"f2"}},
                                                                                                   {.rows_ = {"s1"}},
                                                                                                   {.rows_ = {"s2"}},
                                                                                                   {.rows_ = {"typed1"}},
                                                                                                   {.rows_ = {"typed2"}},
                                                                                                   {.rows_ = {"locked1"}},
                                                                                                   {.rows_ = {"locked2"}},
                                                                                               });
        run_cached_client(peer.config(), [](db_client& db) -> task<void> {
            const auto ex = db.executor();
            db_query fn_q;
            fn_q.select(db_expr::raw_sql("(SELECT x FROM fetch_records(1))"));
            db_query schema_fn_q;
            schema_fn_q.select(db_expr::raw_sql("(SELECT x FROM app.fetch_records(1))"));
            EXPECT_EQ(first_cell_str(co_await ex.with_cache({}).query(fn_q)), "f1");
            EXPECT_EQ(first_cell_str(co_await ex.with_cache({}).query(fn_q)), "f2");
            EXPECT_EQ(first_cell_str(co_await ex.with_cache({}).query(schema_fn_q)), "s1");
            EXPECT_EQ(first_cell_str(co_await ex.with_cache({}).query(schema_fn_q)), "s2");
            pg_query typed;
            typed.select(db_expr::column("x")).from_function(db_expr::call("fetch_records"), "f");
            EXPECT_EQ(first_cell_str(co_await ex.with_cache({}).query(typed)), "typed1");
            EXPECT_EQ(first_cell_str(co_await ex.with_cache({}).query(typed)), "typed2");
            db_query locked;
            locked.select(db_expr::raw_sql("(SELECT v FROM records LIMIT 1 FOR /* lock */ NO KEY UPDATE)"));
            EXPECT_EQ(first_cell_str(co_await ex.with_cache({}).query(locked)), "locked1");
            EXPECT_EQ(first_cell_str(co_await ex.with_cache({}).query(locked)), "locked2");
        });
    }
    {
        // Write and locking queries are explicitly rejected under with_cache() instead of silently bypassing cache.
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {});
        run_cached_client(peer.config(), [](db_client& db) -> task<void> {
            const auto cached = db.executor().with_cache({.duration_ = cache_lifetime});
            db_query locking;
            locking.select(db_expr::column("v")).from("records").lock({.mode_ = db_row_lock::update});
            EXPECT_THROW((void)cached.query(locking), std::invalid_argument);
            db_query upd;
            upd.update("records").set({{"v", db_expr::value("x")}});
            EXPECT_THROW((void)cached.query(upd), std::invalid_argument);
            co_return;
        });
    }
    {
        // Two DB configs with the same database name on different ports (or hosts) MUST NOT collide in a shared cache store;
        // two clients pointing at the same normalized host + port + database with different usernames DO share cache namespace.
        auto shared_store = make_memory_query_cache_store();
        peer_type p1(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, {{.rows_ = {"p1-hit"}}, {.rows_ = {"p1-should-not-miss"}}});
        peer_type p2(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"p2-isolated"}}});
        auto c1 = p1.config();
        c1.database_ = "shared_app_db";
        c1.username_ = "writer_user";
        auto c1_same_endpoint = p1.config();
        c1_same_endpoint.database_ = "shared_app_db";
        c1_same_endpoint.username_ = "reader_user";
        auto c2_diff_port = p2.config();
        c2_diff_port.database_ = "shared_app_db";
        c2_diff_port.username_ = "reader_user";
        db_query q;
        q.select(db_expr::column("v")).from("records");
        run_cached_client(c1, shared_store, {}, [&](db_client& db) -> task<void> {
            EXPECT_EQ(first_cell_str(co_await db.executor().with_cache({}).query(q)), "p1-hit");
        });
        run_cached_client(c1_same_endpoint, shared_store, {}, [&](db_client& db) -> task<void> {
            EXPECT_EQ(first_cell_str(co_await db.executor().with_cache({}).query(q)), "p1-hit");
        });
        run_cached_client(c2_diff_port, shared_store, {}, [&](db_client& db) -> task<void> {
            EXPECT_EQ(first_cell_str(co_await db.executor().with_cache({}).query(q)), "p2-isolated");
        });
    }
#endif
}

template <typename repo_type>
concept can_call_repo_insert_builder = requires(const repo_type& repo) { repo.insert_builder(); };
template <typename repo_type>
concept can_call_repo_update_builder = requires(const repo_type& repo) { repo.update_builder(); };
template <typename repo_type>
concept can_call_repo_delete_builder = requires(const repo_type& repo) { repo.delete_builder(); };
template <typename repo_type>
concept can_call_repo_truncate = requires(const repo_type& repo) { repo.truncate(); };
template <typename repo_type>
concept can_call_repo_query_builder = requires(const repo_type& repo) { repo.query_builder(); };

static_assert(std::same_as<decltype(std::declval<const ruvia::db_executor&>().repository<record>()), ruvia::db_repository<record>>);
static_assert(std::same_as<decltype(std::declval<const ruvia::db_cached_executor&>().repository<record>()), ruvia::db_repository<record>>);
static_assert(can_call_repo_query_builder<ruvia::db_repository<record>>);
static_assert(can_call_repo_insert_builder<ruvia::db_repository<record>>);
static_assert(can_call_repo_update_builder<ruvia::db_repository<record>>);
static_assert(can_call_repo_delete_builder<ruvia::db_repository<record>>);
static_assert(can_call_repo_truncate<ruvia::db_repository<record>>);

}  // namespace query_cache_test
