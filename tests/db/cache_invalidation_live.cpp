#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <mutex>
#include <optional>
#include <semaphore>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/db_client.h"
#include "ruvia/db_installer.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_repository.h"
#include "ruvia/root_task.h"
#include "ruvia/task.h"
#include "ruvia/worker_signal.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#endif
#if defined(RUVIA_ENABLE_MARIADB) && defined(RUVIA_ENABLE_REDIS)
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_server.h"
#include "ruvia/worker_timer.h"
#include "transport/dns/dns_resolver.h"
#endif
#include "db/backend_peer_result.h"
#include "db/cache_test_support.h"

namespace query_cache_test {
namespace {

void expect_single_v(const ruvia::db_rows& rows, std::string_view expected) {
    EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").as<std::string_view>() == expected);
}

#ifdef RUVIA_ENABLE_POSTGRESQL
ruvia::task<std::string> pg_pid_table(const ruvia::db_executor& db, std::string_view prefix) {
    const auto pid = co_await db.query("SELECT pg_backend_pid()");
    co_return std::string(prefix) + std::to_string(pid.front()[0].as<int>().value());
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
class cache_backend_relay final {
public:
    cache_backend_relay(asio::io_context& io, ruvia::port_number backend_port) :
        listener_(io, {asio::ip::address_v4::loopback(), 0}),
        backend_(asio::ip::address_v4::loopback(), backend_port.value()) {
        asio::co_spawn(io, serve(), [this](std::exception_ptr failure) {
            ruvia::test::check_backend_peer("cache relay accept", failure, !listener_.is_open());
            close();
        });
    }
    [[nodiscard]] std::uint16_t port() const {
        return listener_.local_endpoint().port();
    }
    [[nodiscard]] std::size_t reply_chunks() const noexcept {
        return reply_chunks_;
    }
    void hold_next_reply(std::shared_ptr<ruvia::stop_source> stop = {}) {
        const std::scoped_lock lock(hold_mutex_);
        next_reply_hold_.emplace(std::move(stop));
    }
    void clear_reply_hold() {
        const std::scoped_lock lock(hold_mutex_);
        next_reply_hold_.reset();
    }
#ifdef RUVIA_ENABLE_REDIS
    [[nodiscard]] bool wait_for_held_reply(std::chrono::seconds timeout) {
        return held_reply_.try_acquire_for(timeout);
    }
#endif
    void close() noexcept {
        std::error_code ec;
        listener_.close(ec);
        for (const auto& s : sessions_) {
            s->close();
        }
    }

private:
    struct session final {
        explicit session(const asio::any_io_executor& ex) :
            client_(ex),
            database_(ex) {}
        void close() noexcept {
            std::error_code ec;
            client_.close(ec);
            database_.close(ec);
        }
        asio::ip::tcp::socket client_, database_;
    };
    asio::awaitable<void> forward(asio::ip::tcp::socket& from, asio::ip::tcp::socket& to, bool reply) {
        std::array<char, 4096> buf;
        bool holding = false;
        for (;;) {
            const auto n = co_await from.async_read_some(asio::buffer(buf), asio::use_awaitable);
            if (reply) {
                ++reply_chunks_;
                if (!holding) {
                    std::optional<std::shared_ptr<ruvia::stop_source>> stop;
                    {
                        const std::scoped_lock lock(hold_mutex_);
                        stop = std::exchange(next_reply_hold_, std::nullopt);
                    }
                    if (stop) {
                        holding = true;
                        if (*stop) {
                            (*stop)->request_stop();
                        }
                        held_reply_.release();
                    }
                }
                if (holding) {
                    continue;
                }
            }
            co_await asio::async_write(to, asio::buffer(buf.data(), n), asio::use_awaitable);
        }
    }
    asio::awaitable<void> proxy(std::shared_ptr<session> s) {
        co_await s->database_.async_connect(backend_, asio::use_awaitable);
        asio::co_spawn(listener_.get_executor(), forward(s->client_, s->database_, false), [s](std::exception_ptr failure) {
            ruvia::test::check_backend_peer("cache relay request", failure, !s->client_.is_open());
            s->close();
        });
        co_await forward(s->database_, s->client_, true);
    }
    asio::awaitable<void> serve() {
        for (;;) {
            auto s = std::make_shared<session>(listener_.get_executor());
            co_await listener_.async_accept(s->client_, asio::use_awaitable);
            sessions_.push_back(s);
            asio::co_spawn(listener_.get_executor(), proxy(s), [s](std::exception_ptr failure) {
                ruvia::test::check_backend_peer("cache relay response", failure, !s->database_.is_open());
                s->close();
            });
        }
    }
    asio::ip::tcp::acceptor listener_;
    std::vector<std::shared_ptr<session>> sessions_;
    asio::ip::tcp::endpoint backend_;
    std::size_t reply_chunks_{0};
    std::mutex hold_mutex_;
    std::optional<std::shared_ptr<ruvia::stop_source>> next_reply_hold_;
    std::binary_semaphore held_reply_{0};
};

ruvia::task<void> reopen_mariadb_transaction(ruvia::db_transaction& tx, const std::string& table, const std::string& boundary) {
    (void)co_await tx.execute("UPDATE " + table + " SET v = 'committed'");
    (void)co_await tx.execute("CREATE TABLE " + boundary + " (id INT) ENGINE=InnoDB");
    (void)co_await tx.execute("START TRANSACTION");
    (void)co_await tx.execute("UPDATE " + table + " SET v = 'rolled back'");
}
#endif

}  // namespace

TEST(Ruvia, db_query_result_cache_memory_live_shared_rows_and_invalidation) {
    using namespace ruvia;
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "RUVIA_PG_PREPARED_PORT" : "RUVIA_MARIA_PREPARED_PORT", driver);
        if (!config) {
            continue;
        }
        exercised = true;
        const auto store = make_memory_query_cache_store();
        run_cached_client(*config, store, {.duration_ = cache_lifetime, .key_prefix_ = "tenant:a"}, [driver](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            const auto cache = db.query_result_cache().with_options({.timeout_ = std::chrono::seconds(5)});
            if (driver == db_driver::postgresql) {
                (void)co_await db.execute("CREATE TEMPORARY TABLE records (v VARCHAR(32) NOT NULL, b BYTEA NOT NULL)");
                (void)co_await db.execute("INSERT INTO records VALUES ('before', decode('0001ff', 'hex'))");
            } else {
                (void)co_await db.execute("CREATE TEMPORARY TABLE records (v VARCHAR(32) NOT NULL, b BLOB NOT NULL) ENGINE=InnoDB");
                (void)co_await db.execute("INSERT INTO records VALUES ('before', X'0001ff')");
            }
            db_query rows, count;
            rows.select(db_selection::star()).from("records");
            count.select(db_expr::count().as("count")).from("records");
            const auto cached = db.with_cache({});
            db_query joined;
            const auto join_sql = driver == db_driver::postgresql
                ? R"((SELECT v FROM (SELECT 1 AS "order") AS a JOIN (SELECT 1 AS n) AS b ON a.order = b.n, (SELECT 1) AS set, records))"
                : "(SELECT v FROM (SELECT 1 AS `order`) AS a JOIN (SELECT 1 AS n) AS b ON a.order = b.n, records)";
            joined.select(db_expr::raw_sql(join_sql).as("v"));
            expect_single_v(co_await cached.query(joined), "before");
            db_query nested;
            if (driver == db_driver::postgresql) {
                // Only the nested TABLE reads records; the outer relation stays unchanged.
                nested.select(db_expr::raw_sql("(SELECT v FROM (TABLE records) AS r)").as("v")).from("pg_catalog.pg_type").limit(1);
                expect_single_v(co_await cached.query(nested), "before");
                // The initial database result does not borrow the cached encoding.
                const auto first_hit = co_await cached.query(nested);
                const auto second_hit = co_await cached.query(nested);
                const auto original = first_hit.front().at("v").raw_text();
                const auto reused = second_hit.front().at("v").raw_text();
                EXPECT_TRUE(original && reused && original->data() == reused->data());
            }
            expect_single_v(co_await cached.query(rows), "before");
            const auto held = co_await cached.query(rows);
            const auto [page, total] = co_await cached.query_and_count(rows, count);
            EXPECT_EQ(total, 1U);
            EXPECT_EQ(page.front().at("v").raw_text().value().data(), held.front().at("v").raw_text().value().data());
            EXPECT_EQ(page.front().at("b").raw_bytes().value().data(), held.front().at("b").raw_bytes().value().data());
            EXPECT_EQ(co_await read_one(db), "before");
            const auto missing = db.with_cache({.id_ = cache_id}).repository<record>();
            EXPECT_TRUE(co_await missing.find_first({.where_ = db_column<record, "v">() == "absent"}));
            co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                (void)co_await tx.execute("UPDATE records SET v = 'rolled back'");
                co_await tx.rollback();
            });
            auto pending = cached.query(rows);
            co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                (void)co_await tx.execute("UPDATE records SET v = 'after'");
            });
            expect_single_v(co_await std::move(pending), "after");
            expect_single_v(co_await cached.query(joined), "after");
            if (driver == db_driver::postgresql) {
                expect_single_v(co_await cached.query(nested), "after");
            }
            EXPECT_EQ(co_await read_one(db), "after");
            co_await cache.invalidate_tags({"RECORDS"});
            co_await cache.clear();
            expect_single_v(held, "before");
            EXPECT_TRUE(std::ranges::equal(held.front().at("b").raw_bytes().value(), as_bytes(std::string_view("\0\1\xff", 3))));
        });
        run_cached_client(*config, store, {.key_prefix_ = "tenant:b"}, [](db_client& connected) -> task<void> {
            const auto cache = connected.executor().query_result_cache();
            co_await cache.invalidate_tags({"records"});
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT or RUVIA_MARIA_PREPARED_PORT";
    }
}

TEST(Ruvia, db_query_result_cache_live_policy_is_bound_to_executor_not_sql) {
    using namespace ruvia;
    bool exercised = false;
    for (const auto driver : test::database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "RUVIA_PG_PREPARED_PORT" : "RUVIA_MARIA_PREPARED_PORT", driver);
        if (!config) {
            continue;
        }
        exercised = true;
        run_cached_client(*config, [](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_THROW((void)db.with_cache({.duration_ = std::chrono::milliseconds(0)}), std::invalid_argument);
            EXPECT_THROW((void)db.with_cache({.duration_ = std::chrono::milliseconds(-1)}), std::invalid_argument);
            (void)co_await db.execute("CREATE TEMPORARY TABLE records (v VARCHAR(32) NOT NULL)");
            (void)co_await db.execute("INSERT INTO records VALUES ('before')");
            db_query rows, count, miss;
            rows.select(db_expr::column("v")).from("records");
            count.select(db_expr::count().as("count")).from("records");
            miss.select(db_expr::column("v")).from("records").where(db_expr::column("v") == "missing");
            auto pending = [&db, &rows, &count] {
                std::string id(cache_id);
                const auto cached = db.with_cache({.id_ = id, .duration_ = cache_lifetime});
                id[0] = 'X';
                return cached.query_and_count(rows, count);
            }();
            const auto [page, total] = co_await std::move(pending);
            expect_single_v(page, "before");
            EXPECT_EQ(total, 1U);

            // Same id and tags, but the count and single-row derivatives have
            // distinct entries. The original executor and pipeline ignore them.
            const auto cached = db.with_cache({.id_ = cache_id, .duration_ = cache_lifetime});
            expect_single_v(co_await cached.query(miss), "before");
            EXPECT_TRUE((co_await db.query(miss)).empty());
            const auto batch = co_await db.pipeline().query(miss).flush();
            EXPECT_TRUE(batch.at(0).rows().empty());
            const auto repo = cached.repository<record>();
            EXPECT_EQ(co_await repo.count(), 1U);
            EXPECT_FALSE(co_await repo.find_first({.where_ = db_column<record, "v">() == "missing"}));
            EXPECT_TRUE(co_await repo.exists());
            co_await db.in_transaction([&rows](db_transaction& tx) -> task<void> {
                (void)co_await tx.execute("UPDATE records SET v = 'inside'");
                expect_single_v(co_await tx.query(rows), "inside");
                const auto local = co_await tx.with_options({}).pipeline().query(rows).flush();
                expect_single_v(local.at(0).rows(), "inside");
                co_await tx.rollback();
            });
            expect_single_v(co_await cached.query(miss), "before");
            // A full rollback can open a fresh transaction before reporting
            // its result. Committing that empty transaction changes no rows.
            for (const bool batch : {false, true}) {
                co_await db.in_transaction([batch](db_transaction& tx) -> task<void> {
                    (void)co_await tx.execute("UPDATE records SET v = 'discarded'");
                    if (batch) {
                        (void)co_await tx.pipeline().execute("UPDATE records SET v = 'also discarded'").execute("ROLLBACK WORK AND CHAIN").flush();
                    } else {
                        (void)co_await tx.execute("ROLLBACK WORK AND CHAIN");
                    }
                });
                expect_single_v(co_await cached.query(miss), "before");
            }
            // Neither pre-admission cancellation nor a rejected statement
            // can have changed the rows behind the cached id.
            stop_source stopped;
            stopped.request_stop();
            const auto cancelled = db.with_options({.stop_token_ = stopped.token()});
            EXPECT_THROW((void)co_await cancelled.query_stream("UPDATE records SET v = 'unused'"), db_error);
            expect_single_v(co_await cached.query(miss), "before");
            EXPECT_THROW((void)co_await db.query_stream("UPDATE records SET absent_column = 1"), db_error);
            expect_single_v(co_await cached.query(miss), "before");
            EXPECT_THROW((void)co_await db.pipeline().execute("UPDATE records SET absent_column = 1").query("SELECT 1").flush(), db_error);
            expect_single_v(co_await cached.query(miss), "before");
            if (db.driver() == db_driver::mariadb) {
                EXPECT_THROW((void)co_await db.pipeline().execute("UPDATE records SET absent_column = ?", 1).flush(), db_error);
                expect_single_v(co_await cached.query(miss), "before");
            }
            // A shape error after a successful UPDATE must invalidate.
            EXPECT_THROW((void)co_await db.query_stream("UPDATE records SET v = 'after'"), std::invalid_argument);
            EXPECT_TRUE((co_await cached.query(miss)).empty());
            EXPECT_TRUE((co_await cached.query(rows)).empty());
            co_await db.query_result_cache().remove(cache_id);
            expect_single_v(co_await cached.query(rows), "after");
            EXPECT_TRUE(co_await repo.find_first());
        });
    }
    if (!exercised) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT or RUVIA_MARIA_PREPARED_PORT";
    }
}

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_query_result_cache_mariadb_live_exchange_partition_invalidates_both_tables) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance";
    }
    run_cached_client(*config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_statement_policy(db_statement_policy::unnamed_one_shot).with_options({.timeout_ = std::chrono::seconds(5)});
        const auto table = test::isolated_name("ruvia_exchange");
        const auto staging = table + "_staging";
        const std::string columns = " (id INT NOT NULL, v VARCHAR(32)) ENGINE=InnoDB";
        (void)co_await db.execute("CREATE TABLE " + table + columns + " PARTITION BY RANGE (id) (PARTITION p0 VALUES LESS THAN (10))");
        std::exception_ptr failure;
        try {
            (void)co_await db.execute("CREATE TABLE " + staging + columns);
            (void)co_await db.execute("INSERT INTO " + table + " (id, v) VALUES (1, 'old')");
            (void)co_await db.execute("INSERT INTO " + staging + " (id, v) VALUES (2, 'new')");
            db_query current, incoming;
            current.select(db_selection::star()).from(table);
            incoming.select(db_selection::star()).from(staging);
            const auto reads = db.with_cache({.duration_ = cache_lifetime});
            expect_single_v(co_await reads.query(current), "old");
            expect_single_v(co_await reads.query(incoming), "new");
            (void)co_await db.execute("ALTER TABLE " + table + " EXCHANGE PARTITION p0 WITH TABLE ruvia." + staging);
            expect_single_v(co_await reads.query(current), "new");
            expect_single_v(co_await reads.query(incoming), "old");
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP TABLE IF EXISTS " + staging + ", " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_query_result_cache_mariadb_live_single_write_delivery_failure_invalidates_committed_write) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    run_cached_client(*config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_statement_policy(db_statement_policy::unnamed_one_shot).with_options({.timeout_ = std::chrono::seconds(5)});
        const auto table = test::isolated_name("ruvia_cache_delivery_maria");
        const auto boundary = table + "_boundary";
        (void)co_await db.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, v VARCHAR(32)) ENGINE=InnoDB");
        std::exception_ptr failure;
        try {
            (void)co_await db.execute("INSERT INTO " + table + " VALUES (1, 'old')");
            db_query cached;
            const auto reads = db.with_cache({.duration_ = cache_lifetime});
            cached.select(db_selection::star()).from(table);
            const auto old = co_await reads.query(cached);
            expect_single_v(old, "old");

            EXPECT_THROW((void)co_await db.query("UPDATE " + table + " SET v = 'text'"), std::invalid_argument);
            expect_single_v(co_await reads.query(cached), "text");
            EXPECT_THROW((void)co_await db.execute("REPLACE INTO " + table + " (id, v) VALUES (1, ?) RETURNING v", "prepared"), std::invalid_argument);
            expect_single_v(co_await reads.query(cached), "prepared");

            co_await db.in_connection([&table](db_connection& session) -> task<void> {
                (void)co_await session.execute("BEGIN");
                EXPECT_THROW((void)co_await session.query("UPDATE " + table + " SET v = ?", "committed"), std::invalid_argument);
                (void)co_await session.execute("COMMIT");
            });
            expect_single_v(co_await reads.query(cached), "committed");

            for (const bool prep : {false, true}) {
                const std::string_view next = prep ? "exclusive prepared" : "exclusive text";
                co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                    (void)co_await tx.execute("UPDATE " + table + " SET v = ?", next);
                    if (prep) {
                        EXPECT_THROW((void)co_await tx.query("CREATE TABLE " + boundary + " AS SELECT ? AS v", 1), std::invalid_argument);
                    } else {
                        EXPECT_THROW((void)co_await tx.query("CREATE TABLE " + boundary + " AS SELECT 1 AS v"), std::invalid_argument);
                    }
                });
                expect_single_v(co_await reads.query(cached), next);
                (void)co_await db.execute("DROP TABLE " + boundary);
            }

            const auto prepared = db.with_statement_policy(db_statement_policy::cached);
            const auto replace = "REPLACE INTO " + table + " (id, v) VALUES (1, ?) RETURNING *";
            expect_single_v(co_await prepared.query(replace, "before metadata change"), "before metadata change");
            (void)co_await db.execute("ALTER TABLE " + table + " ADD COLUMN extra INT");
            expect_single_v(co_await reads.query(cached), "before metadata change");
            try {
                (void)co_await prepared.query(replace, "after metadata change");
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.vendor_code() == 2057);
            }
            expect_single_v(co_await reads.query(cached), "after metadata change");
            expect_single_v(old, "old");
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP TABLE IF EXISTS " + boundary + ", " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_result_cache_postgresql_extended_timestamp_invalidates_committed_write) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    run_cached_client(*config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_statement_policy(db_statement_policy::cached).with_options({.timeout_ = std::chrono::seconds(5)});
        const auto table = co_await pg_pid_table(db, "ruvia_cache_delivery_");
        (void)co_await db.execute("CREATE TABLE " + table + " AS SELECT 1 AS id, 'initial'::text AS v");
        std::exception_ptr failure;
        try {
            db_query cached;
            const auto reads = db.with_cache({.duration_ = cache_lifetime});
            cached.select(db_expr::column("v")).from(table);
            const auto upd = "UPDATE " + table + " SET v = $1 RETURNING timestamp '294276-01-01' AS stamp";
            (void)co_await db.query(upd, "warm");
            (void)co_await db.query(upd, "old");
            EXPECT_EQ(first_cell_str(co_await reads.query(cached)), "old");
            const auto result = co_await db.query(upd, "new");
            EXPECT_EQ(result.front().at("stamp").raw_text(), "294276-01-01 00:00:00");
            EXPECT_THROW((void)result.front().at("stamp").as<utc_microseconds>(), conversion_error);
            EXPECT_EQ(first_cell_str(co_await reads.query(cached)), "new");

            // Query-path DDL also increments DDL epoch for cached SELECT * statements.
            const auto star_sql = "SELECT * FROM " + table + " WHERE id = $1";
            const auto before = co_await db.query(star_sql, 1);
            EXPECT_EQ(before.column_names().size(), 2U);
            EXPECT_THROW((void)co_await db.query("ALTER TABLE " + table + " ADD COLUMN extra TEXT NOT NULL DEFAULT 'added'"), std::invalid_argument);
            const auto after = co_await db.query(star_sql, 1);
            EXPECT_TRUE(after.column_names().size() == 3U && after.front().at("extra").as<std::string_view>() == "added");
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP TABLE " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_query_result_cache_postgresql_explicit_batch_keeps_committed_prefix) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    decltype(auto) io = test::new_test_io_context();
    worker_attachment att(io);
    const auto store = std::make_shared<memory_query_cache_store>();
    db_client reader(att.worker(), *config, store, db_cache_config{});
    db_client writer(att.worker(), *config);
    test::drive_backend_client(att, writer, [&](db_client& cw) -> task<void> {
        const auto outside = cw.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto prefix = co_await pg_pid_table(outside, "ruvia_cache_batch_");
        const auto tail = prefix + "_tail", mixed = prefix + "_mixed";
        (void)co_await outside.execute("CREATE TABLE " + prefix + " AS SELECT 'old'::text AS v");
        std::exception_ptr failure;
        try {
            (void)co_await outside.execute("CREATE TABLE " + tail + " (v TEXT UNIQUE DEFERRABLE INITIALLY DEFERRED)");
            (void)co_await outside.execute("INSERT INTO " + tail + " VALUES ('cached')");
            (void)co_await outside.execute("CREATE TABLE " + mixed + " AS SELECT decode('00ff','hex') AS payload, ''::text AS blank, 'warm'::text AS label, NULL::text AS missing");
            auto exercise = [&](db_client& cr) -> task<void> {
                const auto db = cr.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                db_query cp, ct, cm;
                const auto reads = db.with_cache({.duration_ = cache_lifetime});
                cp.select(db_selection::star()).from(prefix);
                ct.select(db_selection::star()).from(tail);
                cm.select(db_selection::star()).from(mixed);
                EXPECT_TRUE(first_cell_str(co_await reads.query(cp)) == "old" && first_cell_str(co_await reads.query(ct)) == "cached");
                (void)co_await outside.execute("UPDATE " + tail + " SET v = 'outside'");

                (void)co_await db.pipeline().execute("BEGIN").execute("UPDATE " + tail + " SET v = 'discarded'").execute("ROLLBACK").flush();
                EXPECT_EQ(first_cell_str(co_await reads.query(ct)), "cached");
                EXPECT_THROW((void)co_await db.pipeline().execute("BEGIN").execute("UPDATE " + tail + " SET v = 'd'").execute("ROLLBACK").execute("BEGIN").execute("UPDATE " + prefix + " SET v = 'committed'").execute("END /* commit */").execute("UPDATE " + tail + " SET v = 'd'").query("SELECT 1 / 0").flush(), db_error);
                EXPECT_TRUE(first_cell_str(co_await reads.query(cp)) == "committed" && first_cell_str(co_await reads.query(ct)) == "cached");
                EXPECT_THROW((void)co_await db.pipeline().query("UPDATE " + tail + " SET v = 'd'").query("SELECT 1 / 0").flush(), std::invalid_argument);
                EXPECT_TRUE(first_cell_str(co_await reads.query(ct)) == "cached" && first_cell_str(co_await db.query("SELECT v FROM " + tail)) == "outside");

                // RETURNING precedes deferred uniqueness checks. Only reading
                // through Sync distinguishes a rejection from an unknown outcome.
                const auto pid = co_await pg_pid_table(db, "");
                for (const bool close_early : {false, true}) {
                    auto stream = co_await db.query_stream("INSERT INTO " + tail + " VALUES ('outside') RETURNING v");
                    const auto row = co_await stream.read();
                    EXPECT_TRUE(row && row->at("v").raw_text() == "outside");
                    if (close_early) {
                        co_await stream.close();
                        EXPECT_NE(co_await pg_pid_table(db, ""), pid);
                        EXPECT_EQ(first_cell_str(co_await reads.query(ct)), "outside");
                    } else {
                        try {
                            (void)co_await stream.read();
                            ADD_FAILURE() << "expected deferred unique violation";
                        } catch (const db_error& error) {
                            EXPECT_EQ(error.code(), backend_error_code::command_failed);
                            EXPECT_EQ(error.sqlstate(), "23505");
                        }
                        EXPECT_EQ(co_await pg_pid_table(db, ""), pid);
                        EXPECT_EQ(first_cell_str(co_await reads.query(ct)), "cached");
                    }
                    EXPECT_FALSE(stream.active());
                }

                // Exact encoded size limit on mixed bytea/empty/text/NULL row.
                co_await db.query_result_cache().clear();
                const auto check_mix = [](const db_rows& rows, std::string_view label) {
                    EXPECT_TRUE(rows.size() == 1U && as_chars(*rows[0][0].as<byte_view>()) == std::string_view("\x00\xff", 2) && rows[0][1].as<std::string_view>() == "" && rows[0][2].as<std::string_view>() == label && rows[0][3].is_null());
                };
                check_mix(co_await reads.query(cm), "warm");
                if (store->entries_.empty()) {
                    ADD_FAILURE();
                    co_return;
                }
                const auto sz = store->entries_.begin()->second->size();
                co_await db.query_result_cache().clear();
                store->max_entry_bytes_ = sz;
                (void)co_await outside.execute("UPDATE " + mixed + " SET label = $1", "fits");
                check_mix(co_await reads.query(cm), "fits");
                (void)co_await outside.execute("UPDATE " + mixed + " SET label = $1", "miss");
                const auto retained = co_await reads.query(cm);
                check_mix(retained, "fits");
                co_await db.query_result_cache().clear();
                store->max_entry_bytes_ = sz - 1;
                check_mix(co_await reads.query(cm), "miss");
                (void)co_await outside.execute("UPDATE " + mixed + " SET label = $1", "live");
                check_mix(co_await reads.query(cm), "live");
                check_mix(retained, "fits");
            };
            co_await test::exercise_backend_client(reader, exercise);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await outside.execute("DROP TABLE IF EXISTS " + prefix + ", " + tail + ", " + mixed);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_query_result_cache_postgresql_tx_delete_using_invalidates_only_target_on_commit) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    auto store = std::make_shared<memory_query_cache_store>();
    run_cached_client(*config, store, db_cache_config{}, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMP TABLE delete_target (id INT PRIMARY KEY)");
        (void)co_await db.execute("CREATE TEMP TABLE delete_source (id INT PRIMARY KEY)");
        (void)co_await db.execute("INSERT INTO delete_source VALUES (1)");
        db_query target, source;
        const auto reads = db.with_cache({.duration_ = cache_lifetime});
        target.select(db_selection::star()).from("delete_target");
        source.select(db_selection::star()).from("delete_source");
        for (const bool ret : {false, true}) {
            (void)co_await db.execute("INSERT INTO delete_target VALUES (1)");
            EXPECT_TRUE((co_await reads.query(target)).size() == 1U && (co_await reads.query(source)).size() == 1U);
            const auto fills = store->set_count_;
            pg_query rm;
            rm.delete_from("delete_target", "t").delete_using("delete_source", "s").where(db_expr::binary(db_expr::table_column("t", "id"), db_binary_operator::equal, db_expr::table_column("s", "id")));
            if (ret) {
                rm.returning({db_expr::table_column("t", "id")});
            }
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                store->before_next_advance_ = [&tx](const operation_options&) {
                    EXPECT_FALSE(tx.active());
                };
                if (ret) {
                    const auto rows = co_await tx.query(rm.query());
                    EXPECT_TRUE(rows.size() == 1U && rows.front()[0].as<int>() == 1);
                } else {
                    EXPECT_EQ((co_await tx.with_statement_policy(db_statement_policy::unnamed_one_shot).execute(rm.query())).affected_rows(), 1U);
                }
            });
            store->before_next_advance_ = {};
            EXPECT_EQ((co_await reads.query(source)).size(), 1U);
            EXPECT_EQ(store->set_count_, fills);
            EXPECT_TRUE((co_await reads.query(target)).empty());
            EXPECT_EQ(store->set_count_, fills + 1);
        }
    });
}

TEST(Ruvia, db_query_result_cache_postgresql_tx_pipeline_savepoint_failure_invalidates_prior_writes) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    run_cached_client(*config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_statement_policy(db_statement_policy::cached).with_options({.timeout_ = std::chrono::seconds(5)});
        const auto table = co_await pg_pid_table(db, "ruvia_pg_tx_sp_pipe_");
        (void)co_await db.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, v TEXT NOT NULL)");
        (void)co_await db.execute("INSERT INTO " + table + " (id, v) VALUES (1, 'before')");
        std::exception_ptr failure;
        try {
            db_query cached;
            const auto reads = db.with_cache({.duration_ = cache_lifetime});
            cached.select(db_selection::star()).from(table);
            expect_single_v(co_await reads.query(cached), "before");
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("outer");
                EXPECT_THROW((void)co_await tx.pipeline().execute("UPDATE " + table + " SET v = 'after' WHERE id = 1").execute("SAVEPOINT sp1").query("SELECT 1 / 0").flush(), db_error);
                (void)co_await tx.execute("ROLLBACK TO SAVEPOINT sp1");
            });
            expect_single_v(co_await reads.query(cached), "after");
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP TABLE " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_query_result_cache_mariadb_live_implicit_commit_and_shutdown_drain) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    auto base_cfg = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    if (!base_cfg) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    base_cfg->statement_policy_ = db_statement_policy::unnamed_one_shot;
    enum class mode { rollback,
        cancelled,
        shutdown_tx,
        sp_recovery,
        shutdown_inflight,
        shutdown_idle_tx };
    for (const auto m : {mode::rollback, mode::cancelled, mode::shutdown_tx, mode::sp_recovery, mode::shutdown_inflight, mode::shutdown_idle_tx}) {
        SCOPED_TRACE(static_cast<int>(m));
        decltype(auto) io = test::new_test_io_context();
        worker_attachment att(io);
        auto cfg = *base_cfg;
        std::optional<cache_backend_relay> relay;
        if (m == mode::rollback || m == mode::cancelled || m == mode::shutdown_tx || m == mode::shutdown_inflight) {
            relay.emplace(io, *cfg.port_);
            cfg.port_ = port_number(relay->port());
        }
        const auto store = std::make_shared<memory_query_cache_store>();
        db_client client(att.worker(), cfg, store, db_cache_config{});
        const auto table = test::isolated_name("ruvia_maria_retire");
        const auto boundary = table + "_ddl";
        db_query cached, probe;
        cached.select(db_selection::star()).from(table);
        probe.select(db_selection::star()).from(table).where(db_expr::column("v") == "missing");

        auto scenario = [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = 5s});
            const auto reads = db.with_cache({.id_ = table, .duration_ = cache_lifetime});
            (void)co_await db.execute("CREATE TABLE " + table + " (v VARCHAR(32)) ENGINE=InnoDB");
            std::exception_ptr failure;
            std::optional<bool> adv_after_rb;
            try {
                (void)co_await db.execute("INSERT INTO " + table + " VALUES ('old')");
                expect_single_v(co_await reads.query(cached), "old");
                expect_single_v(co_await reads.query(probe), "old");
                if (m == mode::shutdown_inflight) {
                    const auto got = std::make_shared<stop_source>();
                    const auto reg = got->token().register_callback([&connected]() noexcept {
                        connected.request_stop();
                    });
                    relay->hold_next_reply(got);
                    try {
                        (void)co_await db.execute("UPDATE " + table + " SET v = 'committed'");
                        ADD_FAILURE();
                    } catch (const db_error& e) {
                        EXPECT_EQ(e.code(), backend_error_code::closing);
                    }
                    EXPECT_TRUE(got->stop_requested());
                } else if (m == mode::shutdown_idle_tx) {
                    worker_signal entered(connected.worker()), resume(connected.worker());
                    task_group g(connected.worker());
                    const auto idle = [&db, &table, &boundary, &entered, &resume]() -> task<void> {
                        try {
                            co_await db.in_transaction([&table, &boundary, &entered, &resume](db_transaction& owned) -> task<void> {
                                co_await reopen_mariadb_transaction(owned, table, boundary);
                                entered.notify();
                                co_await resume.wait();
                            });
                            ADD_FAILURE() << "Idle transaction committed during shutdown";
                        } catch (const db_error& error) {
                            entered.notify();
                            // The next command observes the client's stop token
                            // before it can enter the closing pool.
                            EXPECT_EQ(error.code(), backend_error_code::cancelled);
                        } catch (...) {
                            entered.notify();
                            throw;
                        }
                    };
                    g.spawn(idle());
                    co_await entered.wait();
                    connected.request_stop();
                    resume.notify();
                    co_await g.join();
                } else {
                    stop_source stop;
                    auto abandon = [&](db_transaction& tx) -> task<void> {
                        co_await reopen_mariadb_transaction(tx, table, boundary);
                        const auto before = relay ? relay->reply_chunks() : 0;
                        store->before_next_advance_ = [&, before](const operation_options& opts) {
                            adv_after_rb = relay && relay->reply_chunks() > before;
                            EXPECT_FALSE(opts.stop_token_.stop_requested());
                        };
                        if (m != mode::rollback) {
                            stop.request_stop();
                        }
                        throw std::logic_error("abandon");
                    };
                    EXPECT_THROW(
                        co_await db.with_options({.stop_token_ = stop.token()}).in_transaction([&](db_transaction& tx) -> task<void> {
                        if (m == mode::sp_recovery) {
                            try {
                                co_await tx.in_savepoint("scope", [&]() -> task<void> {
                                    co_await abandon(tx);
                                });
                            } catch (...) {
                                EXPECT_FALSE(tx.active());
                                throw;
                            }
                        } else {
                            co_await abandon(tx);
                        }
                    }),
                        std::logic_error);
                    if (m == mode::shutdown_tx) {
                        co_await connected.shutdown();
                        EXPECT_EQ(adv_after_rb, false);
                    } else {
                        expect_single_v(co_await db.query("SELECT v FROM " + table), "committed");
                        // Only a live lease can wait for a ROLLBACK reply.
                        EXPECT_EQ(adv_after_rb, m == mode::rollback);
                        expect_single_v(co_await reads.query(cached), "committed");
                    }
                }
            } catch (...) {
                failure = std::current_exception();
            }
            store->before_next_advance_ = {};
            if (relay) {
                relay->clear_reply_hold();
            }
            if (m == mode::shutdown_tx || m == mode::shutdown_inflight || m == mode::shutdown_idle_tx) {
                co_await connected.shutdown();
                db_client cleaner(att.worker(), *base_cfg, store, db_cache_config{});
                auto verify_drop = [&](db_client& cl) -> task<void> {
                    const auto ex = cl.executor().with_options({.timeout_ = 5s});
                    std::exception_ptr rf;
                    if (!failure) {
                        try {
                            expect_single_v(co_await ex.query("SELECT v FROM " + table), "committed");
                            expect_single_v(co_await ex.with_cache({.id_ = table, .duration_ = cache_lifetime}).query(cached), "committed");
                        } catch (...) {
                            rf = std::current_exception();
                        }
                    }
                    (void)co_await ex.execute("DROP TABLE IF EXISTS " + boundary + ", " + table);
                    if (rf) {
                        std::rethrow_exception(rf);
                    }
                };
                co_await test::exercise_backend_client(cleaner, verify_drop);
            } else {
                (void)co_await db.execute("DROP TABLE IF EXISTS " + boundary + ", " + table);
            }
            if (failure) {
                std::rethrow_exception(failure);
            }
        };
        try {
            test::drive_backend_task(att, test::exercise_backend_client(client, scenario));
        } catch (...) {
            if (relay) {
                relay->close();
            }
            test::retire_backend_attachment(att);
            throw;
        }
        if (relay) {
            relay->close();
        }
        test::retire_backend_attachment(att);
    }
}

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, db_query_result_cache_mariadb_live_host_shutdown_reconnects_redis_by_hostname) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    // Both rollbacks release their SQL slots at shutdown. Their invalidations
    // must share a single Redis slot, even while it is reconnecting.
    const std::array tables{test::isolated_name("ruvia_hosted_cache_a"), test::isolated_name("ruvia_hosted_cache_b")};
    auto sql_cfg = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb, tables.size());
    const auto redis_port = test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!sql_cfg || !redis_port) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT and RUVIA_REDIS_COMMANDS_PORT to isolated instances";
    }
    asio::io_context relay_io;
    cache_backend_relay relay(relay_io, *sql_cfg->port_), redis_relay(relay_io, port_number(*redis_port));
    const port_number rport(redis_relay.port());
    sql_cfg->port_ = port_number(relay.port());
    sql_cfg->statement_policy_ = db_statement_policy::unnamed_one_shot;
    std::jthread relay_thread([&](std::stop_token st) {
        std::stop_callback cb(st, [&] {
            relay_io.stop();
        });
        relay_io.run();
    });
    constexpr std::string_view alias = "hosted-cache";
    std::array<db_query, tables.size()> cached;
    for (std::size_t i = 0; i < tables.size(); ++i) {
        cached[i].select(db_selection::star()).from(tables[i]);
    }
    struct sink_guard final {
        unhandled_failure_sink prev_;
        ~sink_guard() {
            set_unhandled_failure_sink(prev_);
        }
    } const guard{set_unhandled_failure_sink([](std::string_view ctx, std::string_view det) noexcept {
        if (ctx == "invalidating cache after dropped transaction implicit commit") {
            ADD_FAILURE() << ctx << ": " << det;
        }
    })};

    asio::io_context http_io;
    test::tcp_port_reservation res(http_io);
    const auto ep = res.endpoint();
    const auto install_cache = [&](auto& target) {
        target.install(use_db(db_registration_config{.config_ = *sql_cfg, .query_cache_ = db_query_cache_registration{.backend_ = std::string(alias), .policy_ = {.duration_ = 10min, .key_prefix_ = tables.front()}}}))
            .install(use_redis(redis_registration_config{.alias_ = alias, .config_ = {.host_ = "localhost", .port_ = rport, .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1}}));
    };
    auto& host = app();
    host.set_workers({.worker_count_ = 1})
        .set_listeners({{.address_ = "127.0.0.1", .service_ = ruvia::connection_service{.port_ = ep.port()}}});
    install_cache(host);

    auto run_job = [&](auto job, bool retiring) {
        std::binary_semaphore prepared(0), serving(0);
        host.clear_start_hooks().add_start_hook([&] {
            prepared.release();
        }).set_callbacks({.connection_ = [&](server_connection&) -> task<void> {
            serving.release();
            co_return;
        }});
        test::app_run running(host);
        if (!prepared.try_acquire_for(5s)) {
            if (const auto f = running.failure()) {
                std::rethrow_exception(f);
            }
            throw std::runtime_error("host did not prepare");
        }
        {
            asio::ip::tcp::socket conn(http_io);
            conn.connect(ep);
            if (!serving.try_acquire_for(5s)) {
                throw std::runtime_error("host did not admit connection");
            }
        }
        std::array<std::optional<root_task<void>>, tables.size()> pending;
        for (std::size_t i = 0; i < tables.size(); ++i) {
            auto sub = host.worker_for(std::uint64_t{0}).submit([&job, i](web_worker_context& w) {
                return job(w, i);
            });
            if (!sub.accepted()) {
                throw std::runtime_error("job rejected");
            }
            auto result = std::move(sub).take_value();
            if (retiring) {
                if (!relay.wait_for_held_reply(5s)) {
                    throw std::runtime_error("MariaDB did not answer rollback");
                }
                pending[i].emplace(std::move(result));
            } else {
                if (!result.wait_for(10s)) {
                    throw std::runtime_error("job timed out");
                }
                std::move(result).take_value();
            }
        }
        if (retiring) {
            std::binary_semaphore sleeping(0);
            stop_source cs;
            auto sl = host.worker_for(std::uint64_t{0}).submit([&](web_worker_context& w) -> task<void> {
                sleeping.release();
                EXPECT_EQ(co_await sleep_for(w.worker(), 30s, cs.token()), sleep_status::worker_stopping);
                EXPECT_EQ((co_await run_blocking(w.worker(), [] {})).status(), blocking_status::worker_stopping);
            });
            if (!sl.accepted() || !sleeping.try_acquire_for(5s)) {
                cs.request_stop();
                host.request_stop();
                running.join();
                throw std::runtime_error("timer did not start");
            }
            host.request_stop();
            if (!sl.value().wait_for(5s)) {
                cs.request_stop();
                running.join();
                throw std::runtime_error("timer did not cancel");
            }
            std::move(sl).take_value().take_value();
        } else {
            host.request_stop();
        }
        running.join();
        if (retiring) {
            for (auto& result : pending) {
                std::move(*result).take_value();
            }
        }
    };

    std::exception_ptr wf, rf;
    try {
        run_job([&](web_worker_context& w, std::size_t i) -> task<void> {
            if (i == 0) {
                // Retiring a second host on this worker must leave the first
                // host able to reconnect Redis during worker shutdown.
                http_server other(w.worker());
                install_cache(other);
                co_await other.start();
                co_await other.shutdown();
            }
            const auto& table = tables[i];
            const auto boundary = table + "_ddl";
            const auto sql = db(w).with_options({.timeout_ = 5s});
            (void)co_await sql.execute("CREATE TABLE " + table + " (v VARCHAR(32)) ENGINE=InnoDB");
            (void)co_await sql.execute("INSERT INTO " + table + " VALUES ('old')");
            expect_single_v(co_await sql.with_cache({.id_ = table}).query(cached[i]), "old");
            if (i + 1 == tables.size()) {
                const auto sr = std::make_shared<stop_source>();
                redis_relay.hold_next_reply(sr);
                EXPECT_THROW(co_await redis(w, alias).with_options({.timeout_ = 5s, .stop_token_ = sr->token()}).ping(), redis_error);
                dns_resolver(w.worker()).invalidate_cache("localhost", rport);
            }
            struct abandon_tx {};
            EXPECT_THROW(
                co_await sql.in_transaction([&](db_transaction& tx) -> task<void> {
                co_await reopen_mariadb_transaction(tx, table, boundary);
                // Keep rollback in flight until host shutdown cancels the job.
                relay.hold_next_reply();
                throw abandon_tx{};
            }),
                abandon_tx);
        }, true);
    } catch (...) {
        wf = std::current_exception();
    }
    relay.clear_reply_hold();
    redis_relay.clear_reply_hold();
    try {
        run_job([&](web_worker_context& w, std::size_t i) -> task<void> {
            const auto& table = tables[i];
            const auto boundary = table + "_ddl";
            const auto sql = db(w).with_options({.timeout_ = 5s});
            std::exception_ptr check_err;
            if (!wf) {
                try {
                    expect_single_v(co_await sql.query("SELECT v FROM " + table), "committed");
                    expect_single_v(co_await sql.with_cache({.id_ = table}).query(cached[i]), "committed");
                } catch (...) {
                    check_err = std::current_exception();
                }
            }
            (void)co_await sql.execute("DROP TABLE IF EXISTS " + boundary + ", " + table);
            co_await sql.query_result_cache().remove(table);
            const auto st = redis(w, alias).with_options({.timeout_ = 5s});
            for (const auto* name : {&table, &boundary}) {
                const auto match = "ruvia:qc:*:gen:" + *name;
                std::optional<redis_scan_cursor> cur;
                do {
                    const auto page = co_await st.scan({.cursor_ = cur, .match_ = match, .count_ = 128});
                    cur = page.next_cursor();
                    for (const auto& k : page.entries()) {
                        (void)co_await st.del(k);
                    }
                } while (cur);
            }
            if (check_err) {
                std::rethrow_exception(check_err);
            }
        }, false);
    } catch (...) {
        rf = std::current_exception();
    }
    host.clear_start_hooks().set_callbacks({}).clear_listeners().install(clear_db()).install(clear_redis());
    if (wf) {
        std::rethrow_exception(wf);
    }
    if (rf) {
        std::rethrow_exception(rf);
    }
}
#endif
#endif

}  // namespace query_cache_test
