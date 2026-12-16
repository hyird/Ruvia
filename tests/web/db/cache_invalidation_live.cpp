#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/db_executor.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_repository.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#endif
#if defined(RUVIA_ENABLE_MARIADB) && defined(RUVIA_ENABLE_REDIS)
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/failure_report.h"
#include "ruvia/worker_timer.h"
#endif
#include "web/db/cache_test_support.h"
#include "worker_task_fixture.h"

namespace query_cache_test {

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_query_result_cache_mariadb_live_single_write_delivery_failure_invalidates_committed_write) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    run_cached_client(*config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_statement_policy(db_statement_policy::unnamed_one_shot).with_options({.timeout_ = std::chrono::seconds(5)});
        const auto table = test::isolated_name("ruvia_cache_delivery_maria");
        const auto boundary_table = table + "_boundary";
        (void)co_await db.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, v VARCHAR(32)) ENGINE=InnoDB");
        std::exception_ptr failure;
        try {
            (void)co_await db.execute("INSERT INTO " + table + " VALUES (1, 'old')");
            db_query cached;
            cached.select(db_selection::star()).from(table).cache({.duration_ = cache_lifetime});
            const auto value = [](const db_rows& rows) {
                return rows.front().at("v").as<std::string>().value();
            };
            const auto old = co_await db.query(cached);
            EXPECT_EQ(value(old), "old");

            try {
                (void)co_await db.query("UPDATE " + table + " SET v = 'text'");
                ADD_FAILURE() << "query() accepted a result without rows";
            } catch (const std::invalid_argument& error) {
                EXPECT_STREQ(error.what(), "query() requires row-producing SQL");
            }
            EXPECT_EQ(value(co_await db.query(cached)), "text");

            try {
                (void)co_await db.execute("REPLACE INTO " + table + " (id, v) VALUES (1, ?) RETURNING v", "prepared");
                ADD_FAILURE() << "execute() accepted a row set";
            } catch (const std::invalid_argument& error) {
                EXPECT_STREQ(error.what(), "execute() does not accept row-producing SQL");
            }
            EXPECT_EQ(value(co_await db.query(cached)), "prepared");

            for (const bool prepared_boundary : {false, true}) {
                SCOPED_TRACE(prepared_boundary);
                const std::string_view next = prepared_boundary ? "exclusive prepared" : "exclusive text";
                co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                    (void)co_await tx.execute("UPDATE " + table + " SET v = ?", next);
                    // CREATE TABLE commits the earlier update, even if query()
                    // cannot deliver the DDL's command-only reply.
                    try {
                        if (prepared_boundary) {
                            (void)co_await tx.query("CREATE TABLE " + boundary_table + " AS SELECT ? AS v", 1);
                        } else {
                            (void)co_await tx.query("CREATE TABLE " + boundary_table + " AS SELECT 1 AS v");
                        }
                        ADD_FAILURE() << "query() accepted a command-only DDL result";
                    } catch (const std::invalid_argument& error) {
                        EXPECT_STREQ(error.what(), "query() requires row-producing SQL");
                    }
                });
                EXPECT_EQ(value(co_await db.query(cached)), next);
                (void)co_await db.execute("DROP TABLE " + boundary_table);
            }

            const auto prepared = db.with_statement_policy(db_statement_policy::cached);
            const auto replace = "REPLACE INTO " + table + " (id, v) VALUES (1, ?) RETURNING *";
            EXPECT_EQ(value(co_await prepared.query(replace, "before metadata change")), "before metadata change");
            (void)co_await db.execute("ALTER TABLE " + table + " ADD COLUMN extra INT");
            EXPECT_EQ(value(co_await db.query(cached)), "before metadata change");
            // The server executes the cached statement with the new column but
            // Connector/C rejects delivery to its original prepared result.
            try {
                (void)co_await prepared.query(replace, "after metadata change");
                ADD_FAILURE() << "the prepared result accepted a different column count";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
                EXPECT_EQ(error.vendor_code(), 2057);  // CR_NEW_STMT_METADATA
            }
            EXPECT_EQ(value(co_await db.query(cached)), "after metadata change");
            EXPECT_EQ(value(old), "old");
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP TABLE IF EXISTS " + boundary_table);
        (void)co_await db.execute("DROP TABLE " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_result_cache_postgresql_conversion_failure_invalidates_committed_write) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    run_cached_client(*config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_statement_policy(db_statement_policy::cached).with_options({.timeout_ = std::chrono::seconds(5)});
        const auto pid = co_await db.query("SELECT pg_backend_pid()");
        const auto table = "ruvia_cache_delivery_" + std::to_string(pid.front()[0].as<int>().value());
        (void)co_await db.execute("CREATE TABLE " + table + " AS SELECT 'initial'::text AS v");
        std::exception_ptr failure;
        try {
            db_query cached;
            cached.select(db_selection::star()).from(table).cache({.duration_ = cache_lifetime});
            // The cached statement returns a legal PG timestamp whose Unix-epoch
            // microseconds overflow when the driver switches to binary results.
            const auto update = "UPDATE " + table + " SET v = $1 RETURNING timestamp '294276-01-01' AS stamp";
            (void)co_await db.query(update, "warm");
            (void)co_await db.query(update, "old");
            const auto old = co_await db.query(cached);
            EXPECT_EQ(old.front()[0].as<std::string>().value(), "old");
            try {
                (void)co_await db.query(update, "new");
                ADD_FAILURE() << "the binary timestamp should fail result conversion";
            } catch (const db_error& error) {
                EXPECT_EQ(error.kind(), db_error_kind::protocol_mismatch);
            }
            const auto fresh = co_await db.query(cached);
            EXPECT_EQ(fresh.front()[0].as<std::string>().value(), "new");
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
    event_loop_attachment attachment(io);
    db_client reader(attachment.loop(), *config, std::make_shared<memory_query_cache_store>(), db_cache_config{});
    db_client writer(attachment.loop(), *config);
    test::drive_backend_client(attachment, writer, [&](db_client& connected_writer) -> task<void> {
        const auto outside = connected_writer.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto pid = co_await outside.query("SELECT pg_backend_pid()");
        const auto prefix = "ruvia_cache_batch_" + std::to_string(pid.front()[0].as<int>().value());
        const auto tail = prefix + "_tail";
        (void)co_await outside.execute("CREATE TABLE " + prefix + " AS SELECT 'old'::text AS v");
        std::exception_ptr failure;
        try {
            (void)co_await outside.execute("CREATE TABLE " + tail + " AS SELECT 'cached'::text AS v");
            auto exercise = [&](db_client& connected_reader) -> task<void> {
                const auto db = connected_reader.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                db_query cached_prefix;
                cached_prefix.select(db_selection::star()).from(prefix).cache({.duration_ = cache_lifetime});
                db_query cached_tail;
                cached_tail.select(db_selection::star()).from(tail).cache({.duration_ = cache_lifetime});
                const auto read_value = [](db_rows rows) {
                    return rows.front()[0].as<std::string>().value();
                };
                EXPECT_EQ(read_value(co_await db.query(cached_prefix)), "old");
                EXPECT_EQ(read_value(co_await db.query(cached_tail)), "cached");
                (void)co_await outside.execute("UPDATE " + tail + " SET v = 'outside'");

                auto rollback = db.pipeline();
                rollback.execute("BEGIN").execute("UPDATE " + tail + " SET v = 'discarded'").execute("ROLLBACK");
                (void)co_await rollback.flush();
                EXPECT_EQ(read_value(co_await db.query(cached_tail)), "cached");

                auto prefix_then_failure = db.pipeline();
                prefix_then_failure.execute("BEGIN")
                    .execute("UPDATE " + tail + " SET v = 'discarded'")
                    .execute("ROLLBACK")
                    .execute("BEGIN")
                    .execute("UPDATE " + prefix + " SET v = 'committed'")
                    .execute("END /* commit */")
                    .execute("UPDATE " + tail + " SET v = 'discarded'")
                    .query("SELECT 1 / 0");
                EXPECT_THROW((void)co_await prefix_then_failure.flush(), db_error);
                EXPECT_EQ(read_value(co_await db.query(cached_prefix)), "committed");
                EXPECT_EQ(read_value(co_await db.query(cached_tail)), "cached");

                auto local_then_server_failure = db.pipeline();
                local_then_server_failure.query("UPDATE " + tail + " SET v = 'discarded'").query("SELECT 1 / 0");
                EXPECT_THROW((void)co_await local_then_server_failure.flush(), std::invalid_argument);
                EXPECT_EQ(read_value(co_await db.query(cached_tail)), "cached");
                EXPECT_EQ(read_value(co_await db.query("SELECT v FROM " + tail)), "outside");
            };
            co_await test::exercise_backend_client(reader, exercise);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await outside.execute("DROP TABLE IF EXISTS " + prefix + ", " + tail);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_query_result_cache_mixed_rows_honor_the_exact_store_limit) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }

    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    const auto store = std::make_shared<memory_query_cache_store>();
    db_client database(attachment.loop(), *config, store, db_cache_config{});
    db_client writer_client(attachment.loop(), *config);
    auto check_cache = [&](db_client& reader, const db_executor& writer, const std::string& table) -> task<void> {
        const auto db = reader.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto update = "UPDATE " + table + " SET label = $1";
        db_query query;
        query.select(db_selection::star()).from(table).cache({.duration_ = cache_lifetime});
        const auto check_row = [](const db_rows& rows, std::string_view expected) {
            ASSERT_EQ(rows.size(), 1U);
            ASSERT_EQ(rows[0].size(), 4U);
            const auto payload = rows[0][0].as<byte_view>();
            ASSERT_TRUE(payload.has_value());
            EXPECT_EQ(as_chars(*payload), std::string_view("\x00\xff", 2));
            EXPECT_EQ(rows[0][1].as<std::string_view>().value(), "");
            EXPECT_EQ(rows[0][2].as<std::string_view>().value(), expected);
            EXPECT_TRUE(rows[0][3].is_null());
        };

        check_row(co_await db.query(query), "warm");
        if (store->entries_.empty()) {
            ADD_FAILURE() << "The initial result was not cached";
            co_return;
        }
        const auto entry_size = store->entries_.begin()->second.size();
        co_await db.query_result_cache().clear();
        store->set_max_entry_bytes(entry_size);
        (void)co_await writer.execute(update, "fits");
        check_row(co_await db.query(query), "fits");
        (void)co_await writer.execute(update, "miss");
        const auto retained = co_await db.query(query);
        check_row(retained, "fits");

        co_await db.query_result_cache().clear();
        store->set_max_entry_bytes(entry_size - 1);
        check_row(co_await db.query(query), "miss");
        (void)co_await writer.execute(update, "live");
        check_row(co_await db.query(query), "live");
        check_row(retained, "fits");
    };
    // Update from a separate cacheless client. A write through the reader
    // would advance the generation, proving invalidation rather than a hit.
    test::drive_backend_client(attachment, writer_client, [&](db_client& connected) -> task<void> {
        const auto writer = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto backend = co_await writer.query("SELECT pg_backend_pid()");
        const auto table = "ruvia_cached_mixed_" + std::to_string(backend.front()[0].as<int>().value());
        (void)co_await writer.execute("CREATE TABLE " + table + " AS SELECT decode('00ff', 'hex') AS payload, ''::text AS blank, 'warm'::text AS label, NULL::text AS missing");
        auto exercise = [&](db_client& reader) {
            return check_cache(reader, writer, table);
        };
        std::exception_ptr failure;
        try {
            co_await test::exercise_backend_client(database, exercise);
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await writer.execute("DROP TABLE " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

#endif

#ifdef RUVIA_ENABLE_MARIADB
ruvia::task<void> reopen_mariadb_transaction(ruvia::db_transaction& tx, const std::string& table, const std::string& boundary) {
    (void)co_await tx.execute("UPDATE " + table + " SET v = 'committed'");
    (void)co_await tx.execute("CREATE TABLE " + boundary + " (id INT) ENGINE=InnoDB");
    (void)co_await tx.execute("START TRANSACTION");
    (void)co_await tx.execute("UPDATE " + table + " SET v = 'rolled back'");
}

enum class mariadb_cache_retirement { background_rollback,
    shutdown,
    savepoint_recovery };

void exercise_mariadb_implicit_commit_retirement(mariadb_cache_retirement retirement) {
    using namespace ruvia;
    auto config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    config->statement_policy_ = db_statement_policy::unnamed_one_shot;
    const auto backend_config = *config;
    std::optional<cache_backend_relay> relay;
    if (retirement != mariadb_cache_retirement::savepoint_recovery) {
        relay.emplace(io, config->port_.value());
        config->port_ = port_number(relay->port());
    }
    auto store = std::make_shared<memory_query_cache_store>();
    db_client client(attachment.loop(), *config, store, db_cache_config{});
    auto scenario = [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        const auto table = test::isolated_name("ruvia_cache_drop_tx");
        const auto boundary = table + "_ddl";
        (void)co_await db.execute("CREATE TABLE " + table + " (v VARCHAR(32)) ENGINE=InnoDB");
        std::exception_ptr failure;
        std::optional<bool> advanced_after_rollback_reply;
        try {
            (void)co_await db.execute("INSERT INTO " + table + " VALUES ('old')");
            db_query cached;
            cached.select(db_selection::star()).from(table).cache({.duration_ = cache_lifetime});
            const auto read_value = [](const db_rows& rows) {
                return rows.front().at("v").as<std::string>().value();
            };
            EXPECT_EQ(read_value(co_await db.query(cached)), "old");

            stop_source stop;
            auto abandon_reopened_transaction = [&](db_transaction& tx) -> task<void> {
                co_await reopen_mariadb_transaction(tx, table, boundary);
                EXPECT_TRUE(tx.active());

                const auto before_rollback = relay ? relay->reply_chunks() : 0;
                store->before_next_advance_ = [&, before_rollback](const operation_options& options) {
                    advanced_after_rollback_reply = relay && relay->reply_chunks() > before_rollback;
                    EXPECT_FALSE(options.stop_token_.stop_requested());
                };
                // Reject recovery at local admission, without a server reply or
                // an elapsed deadline; the original failure must still escape.
                stop.request_stop();
                throw std::logic_error("abandon reopened transaction");
            };

            try {
                co_await db.with_options({.stop_token_ = stop.token()}).in_transaction([&](db_transaction& tx) -> task<void> {
                    if (retirement == mariadb_cache_retirement::savepoint_recovery) {
                        try {
                            co_await tx.in_savepoint("scope", [&]() -> task<void> {
                                co_await abandon_reopened_transaction(tx);
                            });
                        } catch (...) {
                            EXPECT_FALSE(tx.active());
                            throw;
                        }
                    } else {
                        // The stopped outer operation cannot explicitly roll back.
                        // Its reset returns the slot via background ROLLBACK.
                        co_await abandon_reopened_transaction(tx);
                    }
                });
                ADD_FAILURE() << "the transaction did not propagate its callback failure";
            } catch (const std::logic_error& error) {
                EXPECT_STREQ(error.what(), "abandon reopened transaction");
            }

            if (retirement == mariadb_cache_retirement::shutdown) {
                // The relay cannot deliver the background ROLLBACK reply in
                // this worker turn. Shutdown must drain the invalidation even
                // though it closes the pool before that reply can arrive.
                EXPECT_FALSE(advanced_after_rollback_reply.has_value());
                co_await connected.shutdown();
                EXPECT_EQ(advanced_after_rollback_reply, false);
            } else {
                // An uncached read waits for the one-slot pool to return the
                // lease before checking whether the cache serves stale data.
                EXPECT_EQ(read_value(co_await db.query("SELECT v FROM " + table)), "committed");
                EXPECT_EQ(advanced_after_rollback_reply, retirement == mariadb_cache_retirement::background_rollback);
                EXPECT_EQ(read_value(co_await db.query(cached)), "committed");
            }
        } catch (...) {
            failure = std::current_exception();
        }
        store->before_next_advance_ = {};
        auto drop_tables = [&](const db_executor& cleanup) -> task<void> {
            (void)co_await cleanup.execute("DROP TABLE IF EXISTS " + boundary);
            (void)co_await cleanup.execute("DROP TABLE " + table);
        };
        if (retirement == mariadb_cache_retirement::shutdown) {
            db_client cleaner(attachment.loop(), backend_config);
            auto verify_and_drop = [&](db_client& connected_cleaner) -> task<void> {
                const auto cleanup = connected_cleaner.executor();
                if (!failure) {
                    const auto rows = co_await cleanup.query("SELECT v FROM " + table);
                    EXPECT_EQ(rows.front().at("v").as<std::string>().value(), "committed");
                }
                co_await drop_tables(cleanup);
            };
            co_await test::exercise_backend_client(cleaner, verify_and_drop);
        } else {
            co_await drop_tables(db);
        }
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    try {
        test::drive_backend_task(attachment, test::exercise_backend_client(client, scenario));
    } catch (...) {
        if (relay) {
            relay->close();
        }
        test::retire_backend_attachment(attachment);
        throw;
    }
    if (relay) {
        relay->close();
    }
    test::retire_backend_attachment(attachment);
}

TEST(Ruvia, db_query_result_cache_mariadb_live_reset_invalidates_after_background_rollback) {
    exercise_mariadb_implicit_commit_retirement(mariadb_cache_retirement::background_rollback);
}

TEST(Ruvia, db_query_result_cache_mariadb_live_shutdown_drains_implicit_commit_invalidation) {
    exercise_mariadb_implicit_commit_retirement(mariadb_cache_retirement::shutdown);
}

TEST(Ruvia, db_query_result_cache_mariadb_live_shutdown_invalidates_inflight_committed_write) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    auto config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    cache_backend_relay relay(io, *config->port_);
    config->port_ = port_number(relay.port());
    config->statement_policy_ = db_statement_policy::unnamed_one_shot;
    const auto store = std::make_shared<memory_query_cache_store>();
    db_client client(attachment.loop(), *config, store, db_cache_config{});
    const auto table = test::isolated_name("ruvia_inflight_cache");
    db_query cached;
    cached.select(db_selection::star()).from(table).cache({.id_ = table});
    const auto expect_value = [](const db_rows& rows, std::string_view value) {
        ASSERT_EQ(rows.size(), 1U);
        EXPECT_EQ(rows.front().at("v").as<std::string_view>(), value);
    };

    auto scenario = [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = 5s});
        (void)co_await db.execute("CREATE TABLE " + table + " (v VARCHAR(32)) ENGINE=InnoDB");
        std::exception_ptr write_failure;
        try {
            (void)co_await db.execute("INSERT INTO " + table + " VALUES ('old')");
            expect_value(co_await db.query(cached), "old");
            db_query probe;
            probe.select(db_selection::star()).from(table).where(db_expr::column("v") == "missing").cache({.id_ = table});
            expect_value(co_await db.query(probe), "old");

            // Shut down upon the real UPDATE reply, without delivering it.
            // The write is durable even though the caller loses its result.
            const auto reply_received = std::make_shared<stop_source>();
            const auto stop_on_reply = reply_received->token().register_callback([&connected]() noexcept {
                connected.request_stop();
            });
            relay.hold_next_reply(reply_received);
            try {
                (void)co_await db.execute("UPDATE " + table + " SET v = 'committed'");
                ADD_FAILURE() << "the writer received the withheld reply";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::closing);
            }
            EXPECT_TRUE(reply_received->stop_requested());
        } catch (...) {
            write_failure = std::current_exception();
        }
        relay.clear_reply_hold();
        co_await connected.shutdown();

        db_client reader(attachment.loop(), *config, store, db_cache_config{});
        auto verify_and_drop = [&](db_client& reopened) -> task<void> {
            const auto db_reader = reopened.executor().with_options({.timeout_ = 5s});
            std::exception_ptr read_failure;
            if (!write_failure) {
                try {
                    expect_value(co_await db_reader.query("SELECT v FROM " + table), "committed");
                    expect_value(co_await db_reader.query(cached), "committed");
                } catch (...) {
                    read_failure = std::current_exception();
                }
            }
            (void)co_await db_reader.execute("DROP TABLE " + table);
            if (read_failure) {
                std::rethrow_exception(read_failure);
            }
        };
        co_await test::exercise_backend_client(reader, verify_and_drop);
        if (write_failure) {
            std::rethrow_exception(write_failure);
        }
    };
    try {
        test::drive_backend_task(attachment, test::exercise_backend_client(client, scenario));
    } catch (...) {
        relay.close();
        test::retire_backend_attachment(attachment);
        throw;
    }
    relay.close();
    test::retire_backend_attachment(attachment);
}

TEST(Ruvia, db_query_result_cache_mariadb_live_shutdown_expires_idle_transaction_before_cache_drain) {
    using namespace ruvia;
    auto config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT to an isolated MariaDB instance (database, user and password: ruvia)";
    }
    config->statement_policy_ = db_statement_policy::unnamed_one_shot;
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    const auto store = std::make_shared<memory_query_cache_store>();
    db_client client(attachment.loop(), *config, store, db_cache_config{});
    const auto table = test::isolated_name("ruvia_idle_cache");
    const auto boundary = table + "_ddl";
    db_query cached;
    cached.select(db_selection::star()).from(table).cache({.id_ = table});
    const auto expect_value = [](const db_rows& rows, std::string_view value) {
        ASSERT_EQ(rows.size(), 1U);
        EXPECT_EQ(rows.front().at("v").as<std::string_view>(), value);
    };

    auto scenario = [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        (void)co_await db.execute("CREATE TABLE " + table + " (v VARCHAR(32)) ENGINE=InnoDB");
        std::exception_ptr failure;
        try {
            (void)co_await db.execute("INSERT INTO " + table + " VALUES ('old')");
            expect_value(co_await db.query(cached), "old");
            db_query probe;
            probe.select(db_selection::star()).from(table).where(db_expr::column("v") == "missing").cache({.id_ = table});
            expect_value(co_await db.query(probe), "old");

            auto tx = co_await db.in_transaction([&](db_transaction& owned) -> task<db_transaction> {
                co_await reopen_mariadb_transaction(owned, table, boundary);
                co_return std::move(owned);
            });
            EXPECT_TRUE(tx.active());
            // The handle is still alive; retiring the client must take its
            // committed writes before it stops accepting cache maintenance.
            co_await connected.shutdown();
            EXPECT_FALSE(tx.active());
        } catch (...) {
            failure = std::current_exception();
        }
        co_await connected.shutdown();
        db_client reader(attachment.loop(), *config, store, db_cache_config{});
        auto verify_and_drop = [&](db_client& reopened) -> task<void> {
            const auto cleanup = reopened.executor();
            std::exception_ptr read_failure;
            if (!failure) {
                try {
                    expect_value(co_await cleanup.query("SELECT v FROM " + table), "committed");
                    expect_value(co_await cleanup.query(cached), "committed");
                } catch (...) {
                    read_failure = std::current_exception();
                }
            }
            (void)co_await cleanup.execute("DROP TABLE IF EXISTS " + boundary + ", " + table);
            if (read_failure) {
                std::rethrow_exception(read_failure);
            }
        };
        co_await test::exercise_backend_client(reader, verify_and_drop);
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    test::drive_backend_client(attachment, client, scenario);
}

TEST(Ruvia, db_query_result_cache_mariadb_live_savepoint_recovery_rejection_invalidates_implicit_commit) {
    exercise_mariadb_implicit_commit_retirement(mariadb_cache_retirement::savepoint_recovery);
}

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, db_query_result_cache_mariadb_live_host_shutdown_reconnects_redis_by_hostname) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    auto sql_config = test::live_db_config("RUVIA_MARIA_PREPARED_PORT", db_driver::mariadb);
    const auto redis_port = test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!sql_config || !redis_port) {
        GTEST_SKIP() << "Set RUVIA_MARIA_PREPARED_PORT (database/user/password: ruvia) and RUVIA_REDIS_COMMANDS_PORT (no credentials) to isolated instances";
    }

    asio::io_context relay_io;
    cache_backend_relay relay(relay_io, *sql_config->port_);
    cache_backend_relay redis_relay(relay_io, port_number(*redis_port));
    const port_number redis_relay_port(redis_relay.port());
    sql_config->port_ = port_number(relay.port());
    sql_config->statement_policy_ = db_statement_policy::unnamed_one_shot;
    std::jthread relay_thread([&](std::stop_token stop) {
        std::stop_callback stop_io(stop, [&] {
            relay_io.stop();
        });
        relay_io.run();
    });
    const auto table = test::isolated_name("ruvia_hosted_cache");
    const auto boundary = table + "_ddl";
    constexpr std::string_view redis_alias = "hosted-cache";
    db_query cached;
    cached.select(db_selection::star()).from(table).cache({.id_ = table});
    const auto expect_value = [](const db_rows& rows, std::string_view value) {
        ASSERT_EQ(rows.size(), 1U);
        EXPECT_EQ(rows.front().at("v").as<std::string_view>(), value);
    };

    struct restore_failure_sink final {
        unhandled_failure_sink previous_;
        ~restore_failure_sink() {
            set_unhandled_failure_sink(previous_);
        }
    } const restore_sink{set_unhandled_failure_sink([](std::string_view context, std::string_view detail) noexcept {
        if (context == "invalidating cache after dropped transaction implicit commit") {
            ADD_FAILURE() << context << ": " << detail;
        }
    })};

    asio::io_context http_io;
    test::tcp_port_reservation reservation(http_io);
    const auto endpoint = reservation.endpoint();
    auto& host = app();
    host.set_workers({.worker_count_ = 1})
        .set_listeners({{.address_ = "127.0.0.1", .http_ = endpoint.port(), .dispatch_ = listener_dispatch::connection}})
        .install(use_db(db_registration_config{.config_ = *sql_config, .query_cache_ = db_query_cache_registration{.redis_alias_ = std::string(redis_alias), .policy_ = {.duration_ = 10min, .key_prefix_ = table}}}))
        .install(use_redis(redis_registration_config{.alias_ = redis_alias, .config_ = {.host_ = "localhost", .port_ = redis_relay_port, .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1}}));

    auto run_job = [&](auto job, bool retiring_transaction) {
        std::binary_semaphore prepared(0);
        std::binary_semaphore serving(0);
        host.clear_start_hooks().add_start_hook([&] {
            prepared.release();
        }).set_callbacks({.connection_ = [&](server_connection&) -> task<void> {
            serving.release();
            co_return;
        }});
        test::app_run running(host);
        if (!prepared.try_acquire_for(5s)) {
            if (const auto failure = running.failure()) {
                std::rethrow_exception(failure);
            }
            throw std::runtime_error("host did not prepare its listener and backend capabilities");
        }
        {
            // Admission, not just completion of the startup hook, must have
            // begun before exercising the serving host's shutdown path.
            asio::ip::tcp::socket connection(http_io);
            connection.connect(endpoint);
            if (!serving.try_acquire_for(5s)) {
                throw std::runtime_error("host did not admit its loopback connection");
            }
        }
        auto submitted = host.worker_for(std::uint64_t{0}).submit(std::move(job));
        if (!submitted.accepted() || !submitted.value().wait_for(10s)) {
            throw std::runtime_error("host did not complete its cache test job");
        }
        std::move(submitted).take_value().take_value();
        if (retiring_transaction && !relay.wait_for_held_reply(5s)) {
            throw std::runtime_error("MariaDB did not answer the background rollback");
        }
        if (retiring_transaction) {
            std::binary_semaphore sleeping(0);
            stop_source cancel_sleep;
            auto sleeper = host.worker_for(std::uint64_t{0}).submit([&](web_worker_context& worker) -> task<void> {
                sleeping.release();
                const auto status = co_await sleep_for(worker.worker(), 30s, cancel_sleep.token());
                EXPECT_EQ(status, sleep_status::worker_stopping);
                const auto ordinary = co_await run_blocking(worker.worker(), [] {});
                EXPECT_EQ(ordinary.status(), blocking_status::worker_stopping);
            });
            if (!sleeper.accepted() || !sleeping.try_acquire_for(5s)) {
                cancel_sleep.request_stop();
                host.request_stop();
                running.join();
                throw std::runtime_error("host did not start the ordinary timer");
            }
            host.request_stop();
            if (!sleeper.value().wait_for(5s)) {
                cancel_sleep.request_stop();
                running.join();
                throw std::runtime_error("host did not cancel the ordinary timer during shutdown");
            }
            std::move(sleeper).take_value().take_value();
        } else {
            host.request_stop();
        }
        running.join();
    };

    std::exception_ptr write_failure;
    try {
        run_job([&](web_worker_context& worker) -> task<void> {
            const auto sql = db(worker).with_options({.timeout_ = 5s});
            (void)co_await sql.execute("CREATE TABLE " + table + " (v VARCHAR(32)) ENGINE=InnoDB");
            (void)co_await sql.execute("INSERT INTO " + table + " VALUES ('old')");
            expect_value(co_await sql.query(cached), "old");
            // This predicate cannot return 'old' from SQL: the identical
            // explicit cache id proves the initial read warmed Redis.
            db_query probe;
            probe.select(db_selection::star()).from(table).where(db_expr::column("v") == "missing").cache({.id_ = table});
            expect_value(co_await sql.query(probe), "old");

            // A cancelled command frees its socket before reporting failure.
            // Remove the cached address after that, so the next command must
            // both reconnect and perform a fresh hostname lookup.
            const auto stop_redis = std::make_shared<stop_source>();
            redis_relay.hold_next_reply(stop_redis);
            try {
                co_await redis(worker, redis_alias).with_options({.timeout_ = 5s, .stop_token_ = stop_redis->token()}).ping();
                ADD_FAILURE() << "the Redis command completed without cancellation";
            } catch (const redis_error& redis_failure) {
                EXPECT_EQ(redis_failure.code(), backend_error_code::cancelled);
            }
            dns_resolver(worker.worker()).invalidate_cache("localhost", redis_relay_port);

            struct abandon_transaction {};
            stop_source stop;
            try {
                co_await sql.with_options({.timeout_ = 5s, .stop_token_ = stop.token()}).in_transaction([&](db_transaction& tx) -> task<void> {
                    co_await reopen_mariadb_transaction(tx, table, boundary);
                    // The update's reply was consumed. Withhold only the
                    // following rollback reply, forcing cleanup into shutdown.
                    relay.hold_next_reply();
                    stop.request_stop();
                    throw abandon_transaction{};
                });
                ADD_FAILURE() << "the transaction did not propagate its callback failure";
            } catch (const abandon_transaction&) {
            }
        }, true);
    } catch (...) {
        write_failure = std::current_exception();
    }
    relay.clear_reply_hold();
    redis_relay.clear_reply_hold();

    std::exception_ptr restart_failure;
    try {
        run_job([&](web_worker_context& worker) -> task<void> {
            const auto sql = db(worker).with_options({.timeout_ = 5s});
            std::exception_ptr read_failure;
            if (!write_failure) {
                try {
                    expect_value(co_await sql.query("SELECT v FROM " + table), "committed");
                    expect_value(co_await sql.query(cached), "committed");
                } catch (...) {
                    read_failure = std::current_exception();
                }
            }
            (void)co_await sql.execute("DROP TABLE IF EXISTS " + boundary + ", " + table);
            co_await sql.query_result_cache().remove(table);
            const auto store = redis(worker, redis_alias).with_options({.timeout_ = 5s});
            for (const auto* name : {&table, &boundary}) {
                const auto match = "ruvia:qc:*:gen:" + *name;
                std::optional<redis_scan_cursor> cursor;
                do {
                    const auto page = co_await store.scan({.cursor_ = cursor, .match_ = match, .count_ = 128});
                    cursor = page.next_cursor();
                    for (const auto& key : page.entries()) {
                        (void)co_await store.del(key);
                    }
                } while (cursor);
            }
            if (read_failure) {
                std::rethrow_exception(read_failure);
            }
        }, false);
    } catch (...) {
        restart_failure = std::current_exception();
    }
    host.clear_start_hooks().set_callbacks({}).clear_listeners().install(clear_db()).install(clear_redis());
    if (write_failure) {
        std::rethrow_exception(write_failure);
    }
    if (restart_failure) {
        std::rethrow_exception(restart_failure);
    }
}
#endif
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_result_cache_postgresql_tx_delete_using_invalidates_only_target_on_commit) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    auto store = std::make_shared<memory_query_cache_store>();
    db_client client(attachment.loop(), *config, store, db_cache_config{});
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMP TABLE delete_target (id INT PRIMARY KEY)");
        (void)co_await db.execute("CREATE TEMP TABLE delete_source (id INT PRIMARY KEY)");
        (void)co_await db.execute("INSERT INTO delete_source VALUES (1)");
        db_query target;
        target.select(db_selection::star()).from("delete_target").cache({.duration_ = cache_lifetime});
        db_query source;
        source.select(db_selection::star()).from("delete_source").cache({.duration_ = cache_lifetime});
        for (const bool returning : {false, true}) {
            SCOPED_TRACE(returning);
            (void)co_await db.execute("INSERT INTO delete_target VALUES (1)");
            EXPECT_EQ((co_await db.query(target)).size(), 1U);
            EXPECT_EQ((co_await db.query(source)).size(), 1U);
            const auto fills = store->set_count_;
            pg_query remove;
            remove.delete_from("delete_target", "t").delete_using("delete_source", "s");
            remove.where(db_expr::binary(db_expr::table_column("t", "id"), db_binary_operator::equal, db_expr::table_column("s", "id")));
            if (returning) {
                remove.returning({db_expr::table_column("t", "id")});
            }
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                store->before_next_advance_ = [&tx](const operation_options&) {
                    EXPECT_FALSE(tx.active());
                };
                if (returning) {
                    const auto rows = co_await tx.query(remove.query());
                    EXPECT_EQ(rows.size(), 1U);
                    if (!rows.empty()) {
                        EXPECT_EQ(rows.front()[0].as<int>(), 1);
                    }
                } else {
                    const auto result = co_await tx.with_statement_policy(db_statement_policy::unnamed_one_shot).execute(remove.query());
                    EXPECT_EQ(result.affected_rows(), 1U);
                }
            });
            store->before_next_advance_ = {};
            EXPECT_EQ((co_await db.query(source)).size(), 1U);
            EXPECT_EQ(store->set_count_, fills);
            EXPECT_TRUE((co_await db.query(target)).empty());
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
        const auto pid = co_await db.query("SELECT pg_backend_pid()");
        const auto table = "ruvia_pg_tx_sp_pipe_" + std::to_string(pid.front()[0].as<int>().value());
        (void)co_await db.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, v TEXT NOT NULL)");
        (void)co_await db.execute("INSERT INTO " + table + " (id, v) VALUES (1, 'before')");
        std::exception_ptr failure;
        try {
            db_query cached;
            cached.select(db_selection::star()).from(table).cache({.duration_ = cache_lifetime});
            const auto initial = co_await db.query(cached);
            EXPECT_EQ(initial.size(), 1U);
            if (!initial.empty()) {
                EXPECT_EQ(initial.front().at("v").as<std::string_view>(), std::string_view("before"));
            }

            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("outer");
                auto pipe = tx.pipeline();
                pipe.execute("UPDATE " + table + " SET v = 'after' WHERE id = 1")
                    .execute("SAVEPOINT sp1")
                    .query("SELECT 1 / 0");
                bool threw = false;
                try {
                    (void)co_await pipe.flush();
                } catch (const db_error&) {
                    threw = true;
                }
                EXPECT_TRUE(threw);
                (void)co_await tx.execute("ROLLBACK TO SAVEPOINT sp1");
            });

            const auto fresh = co_await db.query(cached);
            EXPECT_EQ(fresh.size(), 1U);
            if (!fresh.empty()) {
                EXPECT_EQ(fresh.front().at("v").as<std::string_view>(), std::string_view("after"));
            }
        } catch (...) {
            failure = std::current_exception();
        }
        (void)co_await db.execute("DROP TABLE " + table);
        if (failure) {
            std::rethrow_exception(failure);
        }
    });
}

TEST(Ruvia, db_postgresql_query_ddl_increments_ddl_epoch_for_cached_statements) {
    using namespace ruvia;
    const auto config = test::live_db_config("RUVIA_PG_PREPARED_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    run_cached_client(*config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_statement_policy(db_statement_policy::cached).with_options({.timeout_ = std::chrono::seconds(5)});
        const auto pid = co_await db.query("SELECT pg_backend_pid()");
        const auto table = "ruvia_pg_query_ddl_" + std::to_string(pid.front()[0].as<int>().value());
        (void)co_await db.execute("CREATE TABLE " + table + " (id INT PRIMARY KEY, v TEXT NOT NULL)");
        (void)co_await db.execute("INSERT INTO " + table + " (id, v) VALUES (1, 'one')");
        std::exception_ptr failure;
        try {
            const auto select_sql = "SELECT * FROM " + table + " WHERE id = $1";
            const auto first = co_await db.query(select_sql, 1);
            EXPECT_EQ(first.size(), 1U);
            EXPECT_EQ(first.column_names().size(), 2U);

            // Execute DDL via query() rather than execute(); even though
            // query() rejects the non-row-producing SQL after execution,
            // cached prepared statements must still re-describe.
            bool rejected = false;
            try {
                (void)co_await db.query("ALTER TABLE " + table + " ADD COLUMN extra TEXT NOT NULL DEFAULT 'added'");
            } catch (const std::invalid_argument&) {
                rejected = true;
            }
            EXPECT_TRUE(rejected);

            const auto after = co_await db.query(select_sql, 1);
            EXPECT_EQ(after.size(), 1U);
            EXPECT_EQ(after.column_names().size(), 3U);
            if (!after.empty()) {
                EXPECT_EQ(after.front().at("extra").as<std::string_view>(), std::string_view("added"));
            }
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

}  // namespace query_cache_test
