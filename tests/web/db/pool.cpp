#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <future>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <asio/ssl.hpp>
#include <gtest/gtest.h>

#include "db_pipeline_harness.h"
#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_migration.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_repository.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "ruvia/worker_wait.h"
#include "worker_task_fixture.h"

namespace {
using ruvia::test::database_drivers;

struct tx_signal final {
    bool set_{false};
    ruvia::stop_source stop_;

    void notify() noexcept {
        set_ = true;
        stop_.request_stop();
    }

    ruvia::task<void> wait(ruvia::worker_ref worker) const {
        while (!set_) {
            (void)co_await ruvia::sleep_for(worker, std::chrono::seconds(10), stop_.token());
        }
    }
};

#ifdef RUVIA_ENABLE_POSTGRESQL
ruvia::task<void> hold_rolled_back_tx(ruvia::db_executor executor, ruvia::worker_ref worker, tx_signal& entered, const tx_signal& release, tx_signal* closed) {
    struct body final {
        ruvia::worker_ref worker_;
        tx_signal* entered_{nullptr};
        const tx_signal* release_{nullptr};

        ruvia::task<void> operator()(ruvia::db_transaction& tx) const {
            entered_->notify();
            co_await release_->wait(worker_);
            co_await tx.rollback();
        }
    };
    co_await executor.in_transaction(body{worker, &entered, &release});
    if (closed != nullptr) {
        closed->notify();
    }
}

ruvia::task<void> hold_idle_tx(ruvia::db_executor executor, ruvia::worker_ref worker, tx_signal& entered, ruvia::stop_token release_token) {
    struct body final {
        ruvia::worker_ref worker_;
        tx_signal* entered_{nullptr};
        ruvia::stop_token release_token_;

        ruvia::task<void> operator()(ruvia::db_transaction&) const {
            entered_->notify();
            (void)co_await ruvia::sleep_for(worker_, std::chrono::seconds(10), release_token_);
        }
    };
    try {
        co_await executor.in_transaction(body{worker, &entered, std::move(release_token)});
    } catch (const ruvia::db_error&) {
    }
}
#endif

#if defined(RUVIA_ENABLE_POSTGRESQL) || defined(RUVIA_ENABLE_MARIADB)
[[nodiscard]] ruvia::db_config retry_test_config(ruvia::test::backend_startup_peer& peer) {
    auto config = peer.config();
#ifdef RUVIA_ENABLE_POSTGRESQL
    config.driver_ = ruvia::db_driver::postgresql;
#else
    config.driver_ = ruvia::db_driver::mariadb;
#endif
    return config;
}
#endif

}  // namespace

TEST(Ruvia, db_retry_classifies_only_server_transaction_conflicts) {
    using namespace ruvia;
    const auto command_failed = backend_error_code::command_failed;
    EXPECT_TRUE(is_retryable_db_error(db_error(command_failed, db_driver::mariadb, "deadlock", {.kind_ = db_error_kind::deadlock_detected, .vendor_code_ = 1213, .sqlstate_ = "40001"})));
    EXPECT_TRUE(is_retryable_db_error(db_error(command_failed, db_driver::mariadb, "lock wait timeout", {.kind_ = db_error_kind::deadlock_detected, .vendor_code_ = 1205, .sqlstate_ = "HY000"})));
    EXPECT_TRUE(is_retryable_db_error(db_error(command_failed, db_driver::mariadb, "serialization failure", {.kind_ = db_error_kind::serialization_failure, .sqlstate_ = "40001"})));
    EXPECT_TRUE(is_retryable_db_error(db_error(command_failed, db_driver::postgresql, "deadlock", {.kind_ = db_error_kind::deadlock_detected, .sqlstate_ = "40P01"})));
    EXPECT_TRUE(is_retryable_db_error(db_error(command_failed, db_driver::postgresql, "serialization failure", {.kind_ = db_error_kind::serialization_failure, .sqlstate_ = "40001"})));
    EXPECT_FALSE(is_retryable_db_error(db_error(command_failed, db_driver::postgresql, "lock not available", {.kind_ = db_error_kind::lock_timeout, .sqlstate_ = "55P03"})));
    EXPECT_FALSE(is_retryable_db_error(db_error(command_failed, db_driver::mariadb, "duplicate key", {.kind_ = db_error_kind::unique_violation, .vendor_code_ = 1062, .sqlstate_ = "23000"})));
    EXPECT_FALSE(is_retryable_db_error(db_error(backend_error_code::io_error, db_driver::mariadb, "socket error", {.kind_ = db_error_kind::connection_lost, .vendor_code_ = 1213})));
    EXPECT_FALSE(is_retryable_db_error(db_error(backend_error_code::timeout, db_driver::mariadb, "client timeout", {.kind_ = db_error_kind::statement_timeout})));
    EXPECT_FALSE(is_retryable_db_error(db_error(command_failed, std::nullopt, "unknown driver", {.kind_ = db_error_kind::other, .vendor_code_ = 1213})));
}

#if defined(RUVIA_ENABLE_POSTGRESQL) || defined(RUVIA_ENABLE_MARIADB)
TEST(Ruvia, db_retry_invokes_a_fresh_task_and_preserves_its_move_only_result) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<peer_type::postgres_reply>({{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "ROLLBACK"}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}}));
#else
    peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 2}, {.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 2}}), peer_type::after_startup::idle);
#endif
    const auto config = retry_test_config(peer);
    int attempts = 0;
    struct attempt_fn final {
        int* attempts_{nullptr};
        db_driver driver_{};

        task<std::unique_ptr<int>> operator()(db_transaction&) const {
            if (++(*attempts_) == 1) {
                throw db_error(backend_error_code::command_failed, driver_, "lock wait timeout", {.kind_ = db_error_kind::deadlock_detected, .vendor_code_ = 1205});
            }
            co_return std::make_unique<int>(42);
        }
    };
    std::unique_ptr<int> result;
    test::run_db_client(config, {}, [&](db_client& connected) -> task<void> {
        auto pending = connected.executor().in_transaction(
            attempt_fn{&attempts, config.driver_},
            {.max_retries_ = 1, .retry_base_delay_ = std::chrono::milliseconds(1), .retry_max_delay_ = std::chrono::milliseconds(1)});
        EXPECT_EQ(attempts, 0);
        result = co_await std::move(pending);
    });
    EXPECT_EQ(attempts, 2);
    EXPECT_TRUE(result && *result == 42);
}

TEST(Ruvia, db_retry_preserves_the_last_error_and_does_not_repeat_permanent_failures) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<peer_type::postgres_reply>({{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "ROLLBACK"}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "ROLLBACK"}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "ROLLBACK"}}));
#else
    peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 2}, {.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 2}, {.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 2}}), peer_type::after_startup::idle);
#endif
    const auto config = retry_test_config(peer);
    test::run_db_client(config, {}, [&](db_client& connected) -> task<void> {
        for (const bool retryable : {true, false}) {
            int attempts = 0;
            struct fail_fn final {
                int* attempts_{nullptr};
                bool retryable_{false};
                db_driver driver_{};

                task<void> operator()(db_transaction&) const {
                    ++(*attempts_);
                    const std::int64_t code = retryable_ ? (*attempts_ == 1 ? 1213 : 1205) : 1062;
                    throw db_error(
                        backend_error_code::command_failed,
                        driver_,
                        "database command failed",
                        {.kind_ = retryable_ ? db_error_kind::deadlock_detected : db_error_kind::unique_violation, .vendor_code_ = code});
                }
            };
            try {
                co_await connected.executor().in_transaction(
                    fail_fn{&attempts, retryable, config.driver_},
                    {.max_retries_ = 1, .retry_base_delay_ = std::chrono::milliseconds(1), .retry_max_delay_ = std::chrono::milliseconds(1)});
                ADD_FAILURE() << "database retry unexpectedly succeeded";
            } catch (const db_error& error) {
                EXPECT_EQ(error.vendor_code(), retryable ? 1205 : 1062);
            }
            EXPECT_EQ(attempts, retryable ? 2 : 1);
        }
    });
}

TEST(Ruvia, db_retry_cancels_pending_backoff_and_does_not_start_when_stopped) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<peer_type::postgres_reply>({{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "ROLLBACK"}}));
#else
    peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 2}}), peer_type::after_startup::idle);
#endif
    const auto config = retry_test_config(peer);
    stop_source stop;
    test::run_db_client(config, {}, [&](db_client& connected) -> task<void> {
        int attempts = 0;
        const auto worker = connected.worker();
        struct fail_fn final {
            int* attempts_{nullptr};
            worker_ref worker_;
            stop_source* stop_{nullptr};
            db_driver driver_{};

            task<void> operator()(db_transaction&) const {
                if (++(*attempts_) == 1) {
                    const auto posted = worker_.post([stop_value = stop_] {
                        stop_value->request_stop();
                    });
                    EXPECT_EQ(posted.status(), post_status::accepted);
                }
                throw db_error(
                    backend_error_code::command_failed,
                    driver_,
                    "deadlock",
                    {.kind_ = db_error_kind::deadlock_detected, .sqlstate_ = "40P01"});
            }
        };
        for (int call = 0; call < 2; ++call) {
            try {
                const auto executor = connected.executor().with_options({.stop_token_ = stop.token()});
                const db_transaction_options retry_options{.max_retries_ = 2, .retry_base_delay_ = std::chrono::seconds(2), .retry_max_delay_ = std::chrono::seconds(2)};
                co_await executor.in_transaction(fail_fn{&attempts, worker, &stop, config.driver_}, retry_options);
                ADD_FAILURE() << "cancelled database retry unexpectedly succeeded";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::cancelled);
            }
            EXPECT_EQ(attempts, 1);
        }
    });
}
#endif

TEST(Ruvia, db_pool_rejects_zero_capacity_at_configuration) {
    EXPECT_FALSE(ruvia::positive_size::try_from_value(0).has_value());
    EXPECT_THROW((void)ruvia::positive_size(0), std::invalid_argument);
}

TEST(Ruvia, db_native_startup_cancellation_joins_offloaded_steps_before_retirement) {
    for (const auto driver : database_drivers) {
        for (const int mode : {0, 1, 2}) {
            decltype(auto) io = ruvia::test::new_test_io_context();
            ruvia::blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 4});
            std::promise<void> release;
            const auto gate = release.get_future().share();
            ASSERT_EQ(blocking.post([gate] {
                gate.wait();
            }),
                ruvia::post_status::accepted);
            auto attachment = ruvia::event_loop_attachment(io, {.blocking_pool_ = &blocking});
            const auto loop_for_worker = attachment.loop();
            const auto worker = loop_for_worker.worker();
            const auto run = [&]() -> ruvia::task<void> {
                ruvia::db_client client(attachment.loop(), {.driver_ = driver, .host_ = "127.0.0.1", .tls_ = {.ca_file_ = "absent-startup-ca.pem"}});
                ruvia::stop_source stop;
                bool finished = false;
                bool retired = false;
                std::exception_ptr failure;
                const auto connect = [&]() -> ruvia::task<void> {
                    try {
                        co_await client.connect({.timeout_ = mode == 1 ? std::chrono::milliseconds(5) : std::chrono::seconds(2), .stop_token_ = stop.token()});
                        ADD_FAILURE() << "cancelled native startup succeeded";
                    } catch (const ruvia::db_error& error) {
                        EXPECT_EQ(error.code(), mode == 2 ? ruvia::backend_error_code::closing : (mode == 1 ? ruvia::backend_error_code::timeout : ruvia::backend_error_code::cancelled));
                    } catch (...) {
                        failure = std::current_exception();
                    }
                    finished = true;
                };
                const auto shutdown = [&]() -> ruvia::task<void> {
                    co_await client.shutdown();
                    retired = true;
                };
                ruvia::task_group tasks(worker);
                tasks.spawn(connect());
                if (mode == 0) {
                    stop.request_stop();
                } else if (mode == 2) {
                    tasks.spawn(shutdown());
                }
                (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(20));
                EXPECT_FALSE(finished);
                EXPECT_FALSE(retired);
                release.set_value();
                co_await tasks.join();
                EXPECT_TRUE(finished);
                co_await client.shutdown();
                if (failure) {
                    std::rethrow_exception(failure);
                }
            };
            ruvia::test::run_worker_tasks(attachment, run());
            blocking.join();
        }
    }
}

TEST(Ruvia, db_client_needs_a_loop_with_a_blocking_pool_to_look_up_a_dns_host) {
    for (const auto driver : database_drivers) {
        const ruvia::db_config config{.driver_ = driver, .host_ = "localhost", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}};
        bool rejected = false;
        {
            ruvia::worker_pool pool({.loop_count_ = 1, .blocking_pool_ = static_cast<ruvia::blocking_pool*>(nullptr)});
            try {
                ruvia::db_client client(pool.loop(0), config);
            } catch (const std::invalid_argument&) {
                rejected = true;
            }
            pool.join();
        }
        EXPECT_TRUE(rejected);
        // The same configuration is accepted once the loop borrows a pool.
        ruvia::blocking_pool lookups({.thread_count_ = 1});
        ruvia::worker_pool pool({.loop_count_ = 1, .blocking_pool_ = &lookups});
        {
            ruvia::db_client client(pool.loop(0), config);
        }
        pool.join();
        lookups.join();
    }
}

TEST(Ruvia, db_pool_opens_the_configured_number_of_connections) {
    using peer_type = ruvia::test::backend_startup_peer;
    for (const auto driver : database_drivers) {
        peer_type peer(driver == ruvia::db_driver::postgresql ? peer_type::protocol::postgresql : peer_type::protocol::mariadb, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>(), 3);
        auto config = peer.config();
        config.driver_ = driver;
        config.pool_size_per_worker_ = 3;
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto attachment = ruvia::event_loop_attachment(io);
        ruvia::db_client client(attachment.loop(), config);
        // Retained configuration owns its values independently of the caller.
        config.host_ = "invalid host";
        config.port_ = 1;
        config.pool_size_per_worker_ = 1;
        config.connect_timeout_ = std::chrono::milliseconds::zero();
        const auto connected = [](ruvia::db_client& value) -> ruvia::task<void> {
            auto operation = value.executor().query("SELECT 1");
            (void)operation;
            co_return;
        };
        ruvia::test::drive_backend_client(attachment, client, connected);
        peer.wait_for_disconnects();
        EXPECT_EQ(peer.startups(), std::size_t{3});
    }
}

TEST(Ruvia, db_pool_failed_startup_retires_already_connected_slots) {
    using peer_type = ruvia::test::backend_startup_peer;
    for (const auto driver : database_drivers) {
        peer_type peer(driver == ruvia::db_driver::postgresql ? peer_type::protocol::postgresql : peer_type::protocol::mariadb, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>(), 2);
        auto config = peer.config();
        config.driver_ = driver;
        config.pool_size_per_worker_ = 3;
        config.connect_timeout_ = std::chrono::seconds(1);
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto attachment = ruvia::event_loop_attachment(io);
        ruvia::db_client client(attachment.loop(), config);
        bool entered = false;
        bool timed_out = false;
        const auto connected = [&](ruvia::db_client&) -> ruvia::task<void> {
            entered = true;
            co_return;
        };
        try {
            ruvia::test::drive_backend_client(attachment, client, connected);
        } catch (const ruvia::db_error& error) {
            timed_out = error.code() == ruvia::backend_error_code::timeout;
        }
        EXPECT_TRUE(timed_out);
        EXPECT_TRUE(!entered);
        peer.wait_for_disconnects();
        EXPECT_EQ(peer.startups(), std::size_t{2});
    }
}

TEST(Ruvia, db_client_connect_options_cover_authentication_and_own_their_values) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const auto driver : database_drivers) {
        for (const bool cancel : {false, true}) {
            peer_type peer(driver == db_driver::postgresql ? peer_type::protocol::postgresql : peer_type::protocol::mariadb);
            auto config = peer.config();
            config.driver_ = driver;
            config.connect_timeout_ = std::chrono::seconds(5);
            worker_pool loops({.loop_count_ = 1});
            db_client client(loops.loop(0), config);
            stop_source stop;
            operation_options options{.timeout_ = cancel ? std::chrono::seconds(5) : std::chrono::milliseconds(200), .stop_token_ = stop.token()};
            auto cold = client.connect(options);
            options = {};
            loops.start();
            auto connecting = loops.loop(0).submit(std::move(cold)).take_value();
            peer.wait_for_startup();
            if (cancel) {
                stop.request_stop();
            }
            connecting.wait();
            std::optional<std::error_code> code;
            try {
                std::move(connecting).take_value();
            } catch (const db_error& error) {
                code = error.code();
            }
            auto shutdown = loops.loop(0).submit(client.shutdown()).take_value();
            shutdown.wait();
            std::move(shutdown).take_value();
            loops.join();
            EXPECT_TRUE(code == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
            // Release the peer's authentication gate so it can observe EOF.
            peer.authenticate();
            peer.wait_for_disconnects();
        }
    }
}

TEST(Ruvia, db_client_connect_relative_timeout_starts_when_the_cold_task_starts) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const auto driver : database_drivers) {
        peer_type peer(driver == db_driver::postgresql ? peer_type::protocol::postgresql : peer_type::protocol::mariadb);
        auto config = peer.config();
        config.driver_ = driver;
        worker_pool loops({.loop_count_ = 1});
        db_client client(loops.loop(0), config);
        auto cold = client.connect({.timeout_ = std::chrono::seconds(1)});
        std::this_thread::sleep_for(std::chrono::milliseconds(1100));
        loops.start();
        auto connecting = loops.loop(0).submit(std::move(cold)).take_value();
        peer.wait_for_startup();
        peer.authenticate();
        connecting.wait();
        auto shutdown = loops.loop(0).submit(client.shutdown()).take_value();
        shutdown.wait();
        loops.join();
        std::move(connecting).take_value();
        const auto loop = loops.loop(0);
        EXPECT_EQ(client.worker().id(), loop.worker().id());
        std::move(shutdown).take_value();
    }
}

TEST(Ruvia, db_client_connect_options_cancel_and_timeout_queued_dns_without_waiting_for_lookup_threads) {
    using namespace ruvia;
    for (const auto driver : database_drivers) {
        for (const bool cancel : {false, true}) {
            blocking_pool lookups({.thread_count_ = 1});
            std::promise<void> release;
            auto released = release.get_future().share();
            auto entered = std::make_shared<std::promise<void>>();
            auto running = entered->get_future();
            (void)lookups.post([entered, released] {
                entered->set_value();
                released.wait();
            });
            running.wait();
            worker_pool loops({.loop_count_ = 1, .blocking_pool_ = &lookups});
            db_client client(loops.loop(0), {.driver_ = driver, .host_ = "localhost", .port_ = 9, .tls_ = {.mode_ = client_tls_mode::disabled}});
            stop_source stop;
            loops.start();
            auto connecting = loops.loop(0).submit(client.connect({.timeout_ = cancel ? std::chrono::seconds(5) : std::chrono::milliseconds(500), .stop_token_ = stop.token()})).take_value();
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(1);
            while (lookups.stats().queued_ == 0 && std::chrono::steady_clock::now() < until) {
                std::this_thread::yield();
            }
            EXPECT_GT(lookups.stats().queued_, std::size_t{0});
            if (cancel) {
                stop.request_stop();
            }
            connecting.wait();
            std::optional<std::error_code> code;
            try {
                std::move(connecting).take_value();
            } catch (const db_error& error) {
                code = error.code();
            }
            auto shutdown = loops.loop(0).submit(client.shutdown()).take_value();
            shutdown.wait();
            std::move(shutdown).take_value();
            loops.join();
            release.set_value();
            lookups.join();
            EXPECT_TRUE(code == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
        }
    }
}

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_pool_transaction_retirement_checks_server_state_before_reuse) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    // Successful control commands may chain a new transaction or leave
    // autocommit disabled. Failed statements also retire via ROLLBACK.
    for (const auto status : {std::uint16_t{2}, std::uint16_t{3}, std::uint16_t{0}}) {
        for (int ending = 0; ending < 3; ++ending) {
            std::vector<peer_type::maria_reply> replies({{.column_ = std::string(""), .status_ = 3}});
            if (ending == 2) {
                replies.push_back({.error_ = "missing table", .code_ = 1146, .sql_state_ = "42S02"});
            }
            replies.push_back({.column_ = "", .status_ = status});
            replies.push_back({.rows_ = {"available"}});
            peer_type peer(std::move(replies), peer_type::after_startup::idle, status == 2 ? 1 : 2);
            auto config = peer.config();
            config.driver_ = db_driver::mariadb;
            config.pool_size_per_worker_ = 1;
            test::run_db_client(config, {}, [&](db_client& connected) -> task<void> {
                const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                co_await executor.in_transaction([ending](db_transaction& transaction) -> task<void> {
                    if (ending == 0) {
                        co_await transaction.commit();
                    } else if (ending == 1) {
                        co_await transaction.rollback();
                    } else {
                        bool failed = false;
                        try {
                            (void)co_await transaction.query("SELECT * FROM missing_table");
                        } catch (const db_error& error) {
                            failed = error.code() == backend_error_code::command_failed && error.sqlstate() == "42S02";
                        }
                        EXPECT_TRUE(failed);
                    }
                    EXPECT_TRUE(!transaction.active());
                });
                const auto rows = co_await executor.query("SELECT v FROM records");
                EXPECT_EQ(rows.size(), std::size_t{1});
                if (!rows.empty()) {
                    EXPECT_TRUE(rows.front().at("v").as<std::string_view>() == "available");
                }
            });
            EXPECT_EQ(peer.startups(), status == 2 ? std::size_t{1} : std::size_t{2});
        }
    }
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_pool_allows_parallel_transactions_and_reuses_released_connections) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("ROLLBACK")}, {.rows_ = std::vector<std::string>({std::string("available")})}, {.column_ = std::string(""), .command_ = std::string("ROLLBACK")}}), 2);
    auto config = peer.config();
    config.pool_size_per_worker_ = 2;
    config.acquire_timeout_ = std::chrono::milliseconds(100);
    test::run_db_client(config, {}, [&](db_client& value) -> task<void> {
        auto executor = value.executor();
        tx_signal first_entered;
        tx_signal first_release;
        tx_signal first_closed;
        tx_signal second_entered;
        tx_signal second_release;
        task_group held(value.worker());
        held.spawn(hold_rolled_back_tx(executor, value.worker(), first_entered, first_release, &first_closed));
        co_await first_entered.wait(value.worker());
        held.spawn(hold_rolled_back_tx(executor, value.worker(), second_entered, second_release, nullptr));
        co_await second_entered.wait(value.worker());

        bool timed_out = false;
        try {
            (void)co_await executor.query("SELECT exhausted");
        } catch (const db_error& error) {
            timed_out = error.code() == backend_error_code::timeout;
        }
        EXPECT_TRUE(timed_out);

        stop_source stop;
        task_group pending(value.worker());
        bool cancelled = false;
        const auto wait_for_connection = [&]() -> task<void> {
            try {
                (void)co_await executor.with_options({.stop_token_ = stop.token()}).query("SELECT cancelled");
            } catch (const db_error& error) {
                cancelled = error.code() == backend_error_code::cancelled;
            }
        };
        pending.spawn(wait_for_connection());
        stop.request_stop();
        co_await pending.join();
        EXPECT_TRUE(cancelled);

        first_release.notify();
        co_await first_closed.wait(value.worker());
        const auto result = co_await executor.query("SELECT available");
        EXPECT_EQ(result.size(), std::size_t{1});
        second_release.notify();
        co_await held.join();
    });
    peer.wait_for_disconnects();
    EXPECT_EQ(peer.startups(), std::size_t{2});
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{5});
    if (statements.size() == 5) {
        EXPECT_EQ(statements[3].sql_, "SELECT available");
    }
}

TEST(Ruvia, db_postgresql_live_transaction_modes_reset_on_the_same_connection) {
    using namespace ruvia;
    auto config = test::live_db_config("RUVIA_PG_TRANSACTION_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    config->command_timeout_ = std::chrono::seconds(2);
    test::run_db_client(*config, {}, [](db_client& connected) -> task<void> {
        using isolation = db_transaction_isolation;
        using access = db_transaction_access_mode;
        const auto db = connected.executor();
        const auto backend = co_await db.query("SELECT pg_backend_pid() AS pid");
        const auto pid = backend.front().at("pid").as<int>().value();
        (void)co_await db.execute("CREATE TEMP TABLE ruvia_transaction_modes (id integer PRIMARY KEY)");

        const auto expect_modes = [pid](db_transaction& transaction, std::string_view isolation_name, std::string_view read_only, std::string_view deferrable) -> task<void> {
            const auto rows = co_await transaction.query(
                "SELECT pg_backend_pid() AS pid, current_setting('transaction_isolation') AS isolation, "
                "current_setting('transaction_read_only') AS read_only, current_setting('transaction_deferrable') AS deferrable");
            EXPECT_EQ(rows.front().at("pid").as<int>(), pid);
            EXPECT_EQ(rows.front().at("isolation").as<std::string_view>(), isolation_name);
            EXPECT_EQ(rows.front().at("read_only").as<std::string_view>(), read_only);
            EXPECT_EQ(rows.front().at("deferrable").as<std::string_view>(), deferrable);
        };

        for (const bool custom_defaults : {false, true}) {
            // Distinct defaults ensure that every explicit option is observable.
            (void)co_await db.execute(custom_defaults
                    ? "SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY, DEFERRABLE"
                    : "SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL READ COMMITTED, READ WRITE, NOT DEFERRABLE");
            for (const auto& [level, isolation_name] : std::array{
                     std::pair{isolation::default_, custom_defaults ? "repeatable read" : "read committed"},
                     std::pair{isolation::read_uncommitted, "read uncommitted"},
                     std::pair{isolation::read_committed, "read committed"},
                     std::pair{isolation::repeatable_read, "repeatable read"},
                     std::pair{isolation::serializable, "serializable"},
                 }) {
                for (const auto mode : {access::default_, access::read_write, access::read_only}) {
                    SCOPED_TRACE(::testing::Message() << custom_defaults << " / " << isolation_name << " / " << static_cast<unsigned>(mode));
                    co_await db.in_transaction([&](db_transaction& transaction) -> task<void> {
                        const bool read_only = mode == access::read_only || (mode == access::default_ && custom_defaults);
                        co_await expect_modes(transaction, isolation_name, read_only ? "on" : "off", custom_defaults ? "on" : "off");
                        co_await transaction.rollback();
                    }, {.isolation_ = level, .access_mode_ = mode});
                }
            }
        }

        const auto expect_only_committed_row = [&]() -> task<void> {
            co_await db.in_transaction([&](db_transaction& fresh) -> task<void> {
                co_await expect_modes(fresh, "repeatable read", "on", "on");
                const auto rows = co_await fresh.query("SELECT id FROM ruvia_transaction_modes ORDER BY id");
                EXPECT_EQ(rows.size(), 1U);
                if (!rows.empty()) {
                    EXPECT_EQ(rows.front().at("id").as<int>(), 1);
                }
                co_await fresh.commit();
            });
        };

        co_await db.in_transaction([&](db_transaction& writer) -> task<void> {
            (void)co_await writer.execute("SET TRANSACTION NOT DEFERRABLE");
            co_await expect_modes(writer, "read committed", "off", "off");
            (void)co_await writer.execute("INSERT INTO ruvia_transaction_modes VALUES (1)");
            co_await writer.commit();
        }, {.isolation_ = isolation::read_committed, .access_mode_ = access::read_write});
        co_await expect_only_committed_row();

        co_await db.in_transaction([&](db_transaction& reader) -> task<void> {
            co_await expect_modes(reader, "serializable", "on", "on");
            co_await reader.savepoint("before_write");
            try {
                (void)co_await reader.execute("CREATE TABLE ruvia_read_only_probe (id integer)");
                ADD_FAILURE() << "PostgreSQL allowed a write in a read-only transaction";
            } catch (const db_error& failure) {
                EXPECT_EQ(failure.code(), backend_error_code::command_failed);
                EXPECT_EQ(failure.sqlstate(), "25006");
            }
            co_await reader.rollback_to_savepoint("before_write");
            co_await reader.commit();
        }, {.isolation_ = isolation::serializable, .access_mode_ = access::read_only});

        co_await db.in_transaction([](db_transaction& discard) -> task<void> {
            (void)co_await discard.execute("SET TRANSACTION NOT DEFERRABLE");
            (void)co_await discard.execute("INSERT INTO ruvia_transaction_modes VALUES (2)");
            co_await discard.rollback();
        }, {.isolation_ = isolation::serializable, .access_mode_ = access::read_write});

        co_await expect_only_committed_row();
    });
}

TEST(Ruvia, db_postgresql_live_nested_savepoints_recover_and_reuse_the_connection) {
    using namespace ruvia;
    auto config = test::live_db_config("RUVIA_PG_TRANSACTION_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    config->command_timeout_ = std::chrono::seconds(2);
    test::run_db_client(*config, {}, [](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        const auto backend = co_await db.query("SELECT pg_backend_pid() AS pid");
        const auto pid = backend.front().at("pid").as<int>().value();
        (void)co_await db.execute("CREATE TEMP TABLE ruvia_savepoint_items (id integer PRIMARY KEY)");
        constexpr std::string_view insert = "INSERT INTO ruvia_savepoint_items VALUES ($1)";
        constexpr std::string_view select = "SELECT id, pg_backend_pid() AS pid FROM ruvia_savepoint_items ORDER BY id";
        constexpr std::string_view stage = "Stage \"Quoted";
        const auto expect_rows = [pid](const db_rows& rows, std::initializer_list<int> ids) {
            ASSERT_EQ(rows.size(), ids.size());
            auto id = ids.begin();
            for (const auto& row : rows) {
                EXPECT_EQ(row.at("id").as<int>(), *id++);
                EXPECT_EQ(row.at("pid").as<int>(), pid);
            }
        };

        co_await db.in_transaction([&](db_transaction& transaction) -> task<void> {
            (void)co_await transaction.execute(insert, 1);
            co_await transaction.savepoint(stage);
            (void)co_await transaction.execute(insert, 2);
            co_await transaction.savepoint(stage);
            (void)co_await transaction.execute(insert, 3);
            co_await transaction.savepoint("child");
            (void)co_await transaction.execute(insert, 4);

            // Rollback targets the inner name, erases its child, and leaves the target reusable.
            co_await transaction.rollback_to_savepoint(stage);
            expect_rows(co_await transaction.query(select), {1, 2});
            (void)co_await transaction.execute(insert, 5);
            co_await transaction.rollback_to_savepoint(stage);
            expect_rows(co_await transaction.query(select), {1, 2});

            co_await transaction.savepoint("child");
            (void)co_await transaction.execute(insert, 6);
            co_await transaction.release_savepoint(stage);
            expect_rows(co_await transaction.query(select), {1, 2, 6});

            // The outer savepoint must still be available when the next statement fails.
            try {
                (void)co_await transaction.execute(insert, 1);
                ADD_FAILURE() << "PostgreSQL accepted a duplicate primary key";
            } catch (const db_error& failure) {
                EXPECT_EQ(failure.code(), backend_error_code::command_failed);
                EXPECT_EQ(failure.sqlstate(), "23505");
            }
            EXPECT_TRUE(transaction.active());
            co_await transaction.rollback_to_savepoint(stage);
            expect_rows(co_await transaction.query(select), {1});

            db_query selected;
            selected.select(db_expr::column("id")).from("ruvia_savepoint_items");
            db_query failing_count;
            failing_count.select(db_expr::column("missing_column").as("count")).from("ruvia_savepoint_items");
            try {
                (void)co_await transaction.query_and_count(selected, failing_count);
                ADD_FAILURE() << "PostgreSQL accepted an unknown count column";
            } catch (const db_error& failure) {
                EXPECT_EQ(failure.code(), backend_error_code::command_failed);
                EXPECT_EQ(failure.sqlstate(), "42703");
            }
            EXPECT_TRUE(transaction.active());
            co_await transaction.rollback_to_savepoint(stage);

            (void)co_await transaction.execute(insert, 7);
            co_await transaction.release_savepoint(stage);
            (void)co_await transaction.execute(insert, 8);
            co_await transaction.commit();
            EXPECT_FALSE(transaction.active());
        });

        co_await db.in_transaction([&](db_transaction& fresh) -> task<void> {
            expect_rows(co_await fresh.query(select), {1, 7, 8});
            co_await fresh.commit();
        });

        bool ended_active = false;
        co_await db.in_transaction([&](db_transaction& ended) -> task<void> {
            co_await ended.savepoint(stage);
            try {
                (void)co_await ended.query("COMMIT");
                ADD_FAILURE() << "query accepted a control command without rows";
            } catch (const std::invalid_argument&) {
            }
            ended_active = ended.active();
            EXPECT_FALSE(ended_active);
            if (ended_active) {
                co_await ended.rollback();
            }
        });
        if (ended_active) {
            co_return;
        }
        expect_rows(co_await db.query(select), {1, 7, 8});

        db_query selected;
        selected.select(db_expr::column("id")).from("ruvia_savepoint_items");
        bool malformed_active = false;
        co_await db.in_transaction([&](db_transaction& malformed_result) -> task<void> {
            co_await malformed_result.savepoint(stage);
            db_query multiple_counts;
            multiple_counts.select(db_expr::column("id").as("count")).from("ruvia_savepoint_items");
            try {
                (void)co_await malformed_result.query_and_count(selected, multiple_counts);
                ADD_FAILURE() << "query accepted multiple count rows";
            } catch (const conversion_error& failure) {
                EXPECT_EQ(failure.code(), conversion_error::code_type::unexpected_row_count);
            }
            malformed_active = malformed_result.active();
            EXPECT_FALSE(malformed_active);
            if (malformed_active) {
                co_await malformed_result.rollback();
            }
        });
        if (malformed_active) {
            co_return;
        }
        co_await db.in_transaction([pid](db_transaction& replacement) -> task<void> {
            const auto replacement_backend = co_await replacement.query("SELECT pg_backend_pid() AS pid");
            EXPECT_NE(replacement_backend.front().at("pid").as<int>(), pid);
            co_await replacement.commit();
        });
    });
}

TEST(Ruvia, db_pool_shutdown_wakes_waiters_while_all_connections_are_leased) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}}), 2);
    auto config = peer.config();
    config.pool_size_per_worker_ = 2;
    test::run_db_client(config, {}, [&](db_client& value) -> task<void> {
        auto executor = value.executor();
        tx_signal first_entered;
        tx_signal second_entered;
        stop_source release;
        task_group held(value.worker());
        held.spawn(hold_idle_tx(executor, value.worker(), first_entered, release.token()));
        co_await first_entered.wait(value.worker());
        held.spawn(hold_idle_tx(executor, value.worker(), second_entered, release.token()));
        co_await second_entered.wait(value.worker());
        task_group pending(value.worker());
        bool closing = false;
        const auto wait_for_connection = [&]() -> task<void> {
            try {
                (void)co_await executor.query("SELECT blocked");
            } catch (const db_error& error) {
                closing = error.code() == backend_error_code::closing;
            }
        };
        pending.spawn(wait_for_connection());
        value.request_stop();
        co_await pending.join();
        EXPECT_TRUE(closing);
        release.request_stop();
        co_await held.join();
    });
    peer.wait_for_disconnects();
}
#endif

namespace {

using ruvia::test::throws_on;

[[nodiscard]] ruvia::db_config test_db_config() {
#ifdef RUVIA_ENABLE_MARIADB
    return ruvia::db_config{.driver_ = ruvia::db_driver::mariadb};
#else
    return ruvia::db_config{.driver_ = ruvia::db_driver::postgresql};
#endif
}

// A loop a migrator can bind; its default blocking pool admits a DNS host.
struct migrator_loop final {
    ruvia::worker_pool loops_{{.loop_count_ = 1}};

    [[nodiscard]] ruvia::event_loop_ref loop() const {
        return loops_.loop(0);
    }
};

}  // namespace

TEST(Ruvia, db_error_carries_category_and_native_diagnostics) {
    const ruvia::db_error timeout(
        ruvia::backend_error_code::timeout,
        ruvia::db_driver::mariadb,
        "timeout",
        {.kind_ = ruvia::db_error_kind::statement_timeout, .vendor_code_ = 1205, .sqlstate_ = "HY000"});
    const ruvia::db_error unique_violation(
        ruvia::backend_error_code::command_failed,
        ruvia::db_driver::postgresql,
        "duplicate key",
        {.kind_ = ruvia::db_error_kind::unique_violation, .sqlstate_ = "23505", .constraint_name_ = "uq_jobs_key"});
    const ruvia::db_error cancelled(ruvia::backend_error_code::cancelled, ruvia::db_driver::postgresql, "cancelled");
    const ruvia::db_error closing(ruvia::backend_error_code::closing, ruvia::db_driver::mariadb, "closing");
    const ruvia::db_error io_failure(ruvia::backend_error_code::io_error, ruvia::db_driver::postgresql, "io failure");
    EXPECT_TRUE(timeout.code() == ruvia::backend_error_code::timeout);
    EXPECT_TRUE(timeout.kind() == ruvia::db_error_kind::statement_timeout);
    EXPECT_TRUE(timeout.driver() == ruvia::db_driver::mariadb);
    EXPECT_TRUE(timeout.vendor_code() == 1205);
    EXPECT_TRUE(timeout.sqlstate() == "HY000");
    EXPECT_TRUE(unique_violation.kind() == ruvia::db_error_kind::unique_violation);
    EXPECT_TRUE(unique_violation.driver() == ruvia::db_driver::postgresql);
    EXPECT_TRUE(unique_violation.sqlstate() == "23505");
    EXPECT_TRUE(unique_violation.constraint_name() == "uq_jobs_key");
    EXPECT_TRUE(!unique_violation.vendor_code());
    EXPECT_TRUE(cancelled.code() == ruvia::backend_error_code::cancelled);
    EXPECT_TRUE(!cancelled.vendor_code());
    EXPECT_TRUE(!cancelled.sqlstate());
    EXPECT_TRUE(!cancelled.constraint_name());
    EXPECT_TRUE(closing.code() == ruvia::backend_error_code::closing);
    EXPECT_TRUE(io_failure.code() == ruvia::backend_error_code::io_error);
    EXPECT_TRUE(io_failure.kind() == ruvia::db_error_kind::connection_lost);
    EXPECT_TRUE(timeout.code() == std::errc::timed_out);
    EXPECT_TRUE(cancelled.code() == std::errc::operation_canceled);
    EXPECT_TRUE(unique_violation.code() == ruvia::backend_error_code::command_failed);
    EXPECT_TRUE(unique_violation.code() != std::errc::io_error);
    EXPECT_TRUE(closing.code().category() == unique_violation.code().category());
    EXPECT_TRUE(static_cast<bool>(ruvia::make_error_code(ruvia::backend_error_code::not_configured)));
    for (const auto* error : {&timeout, &cancelled, &unique_violation}) {
        try {
            throw *error;
        } catch (const ruvia::db_error& diagnostic) {
            EXPECT_TRUE(diagnostic.code() == error->code());
            EXPECT_TRUE(diagnostic.kind() == error->kind());
            EXPECT_TRUE(diagnostic.driver() == error->driver());
            EXPECT_TRUE(diagnostic.vendor_code() == error->vendor_code());
            EXPECT_TRUE(diagnostic.sqlstate() == error->sqlstate());
            EXPECT_TRUE(diagnostic.constraint_name() == error->constraint_name());
        } catch (const std::system_error& caught) {
            ADD_FAILURE() << "expected db_error, got system_error: " << caught.what();
        }
    }
}

TEST(Ruvia, db_config_rejects_non_positive_timeouts) {
    const migrator_loop loop;
    for (const auto driver : database_drivers) {
        ruvia::db_config config{.driver_ = driver};
        for (const auto field : {&ruvia::db_config::connect_timeout_, &ruvia::db_config::read_timeout_, &ruvia::db_config::write_timeout_, &ruvia::db_config::command_timeout_, &ruvia::db_config::acquire_timeout_, &ruvia::db_config::transaction_timeout_}) {
            for (const auto invalid : {std::chrono::milliseconds(0), std::chrono::milliseconds(-1)}) {
                config.*field = invalid;
                EXPECT_THROW((void)ruvia::db_client(loop.loop(), config), std::invalid_argument);
                EXPECT_THROW((void)ruvia::db_migrator(loop.loop(), config), std::invalid_argument);
            }
            (config.*field).reset();
        }
    }
}

TEST(Ruvia, db_client_rejects_explicit_zero_instead_of_selecting_the_default_port) {
    const migrator_loop loop;
    for (const auto driver : database_drivers) {
        EXPECT_THROW((void)ruvia::db_client(loop.loop(), {.driver_ = driver, .port_ = 0}), std::invalid_argument);
    }
}

TEST(Ruvia, db_migrator_rejects_non_positive_lock_timeouts) {
    const migrator_loop loop;
    ruvia::db_migrator_options options;
    for (const auto invalid : {std::chrono::milliseconds(0), std::chrono::milliseconds(-1)}) {
        options.lock_timeout_ = invalid;
        EXPECT_TRUE(throws_on([&] {
            ruvia::db_migrator migrator(loop.loop(), test_db_config(), options);
        }));
    }
}

TEST(Ruvia, db_migrator_validates_before_opening_connection) {
    const std::array migrations{
        ruvia::db_migration{{.id_ = "Version_001", .sql_ = "SELECT 1"}},
        ruvia::db_migration{{.id_ = "Version_002", .sql_ = "SELECT 2"}},
        ruvia::db_migration{{.id_ = "version_001", .sql_ = "SELECT 3"}},
    };
    const migrator_loop loop;
    const ruvia::db_migrator migrator(loop.loop(), test_db_config());
    EXPECT_THROW((void)migrator.migrate(migrations), std::invalid_argument);
    for (const auto id : {"\fversion", "version\v"}) {
        const std::array plan{ruvia::db_migration{{.id_ = id, .sql_ = "SELECT 1"}}};
        EXPECT_THROW((void)migrator.migrate(plan), std::invalid_argument);
    }
}

TEST(Ruvia, db_migrator_host_bridge_rejects_calls_from_a_worker) {
    migrator_loop worker;
    worker.loops_.start();
    const auto run = []() -> ruvia::task<void> {
        ruvia::stop_source stop;
        stop.request_stop();
        EXPECT_THROW((void)ruvia::db_migrator::run(test_db_config(), {}, {}, {.stop_token_ = stop.token()}), std::logic_error);
        co_return;
    };
    worker.loop().submit(run()).take_value().take_value();
    worker.loops_.join();
}

TEST(Ruvia, db_migrator_distinguishes_sql_trivia_from_migration_text) {
    using namespace ruvia;
    for (const auto driver : database_drivers) {
        auto config = db_config{.driver_ = driver};
        const auto validation_error = [&](std::string_view sql) {
            const std::array migrations{db_migration{{.id_ = "001", .sql_ = std::string(sql)}}};
            stop_source stop;
            stop.request_stop();
            try {
                (void)db_migrator::run(config, migrations, {}, {.stop_token_ = stop.token()});
                ADD_FAILURE() << "migration unexpectedly ran despite a pre-requested stop";
            } catch (const std::invalid_argument& error) {
                return std::string(error.what());
            } catch (const db_error& error) {
                EXPECT_TRUE(error.code() == backend_error_code::cancelled);
            }
            return std::string();
        };
        EXPECT_EQ(validation_error(" \t\f\v; /* ordinary comment */;\r\n"), std::string("database migration SQL must not be empty"));
        EXPECT_EQ(validation_error("CREATE TABLE t (a INT);\f\v /* ordinary comment */"), std::string());
        const auto empty_comment_error = driver == db_driver::mariadb ? std::string() : std::string("database migration SQL must not be empty");
        EXPECT_EQ(validation_error("/*!40101 CREATE TABLE t (a INT) */;"), empty_comment_error);
        EXPECT_EQ(validation_error("/*M!100000 CREATE TABLE t (a INT) */;"), empty_comment_error);
        const auto second_statement_error = driver == db_driver::mariadb ? std::string("database migration must contain exactly one SQL statement") : std::string();
        EXPECT_EQ(validation_error("CREATE TABLE a (v INT); /*M!100000 CREATE TABLE b (v INT) */"), second_statement_error);
        if (driver == db_driver::postgresql) {
            EXPECT_EQ(validation_error("SELECT a ` 1; DROP TABLE t"), std::string("database migration must contain exactly one SQL statement"));
        } else {
            EXPECT_EQ(validation_error("SELECT `a;b` FROM t"), std::string());
            EXPECT_EQ(validation_error("SELECT `a;b` FROM t; SELECT 2"), std::string("database migration must contain exactly one SQL statement"));
        }
    }
}

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_migrator_treats_mariadb_double_dash_at_end_of_sql_as_comment) {
    // The cold run is never started: only validation can reject the list.
    const migrator_loop loop;
    const auto validation_error = [&](std::string_view sql) {
        const std::array<ruvia::db_migration, 1> migrations{{
            ruvia::db_migration{{.id_ = "001", .sql_ = std::string(sql)}},
        }};
        auto config = ruvia::db_config{.driver_ = ruvia::db_driver::mariadb, .port_ = std::uint16_t{1}};
        config.tls_.mode_ = ruvia::client_tls_mode::disabled;
        const ruvia::db_migrator migrator(loop.loop(), config);
        try {
            (void)migrator.migrate(std::span<const ruvia::db_migration>(migrations));
        } catch (const std::invalid_argument& error) {
            return std::string(error.what());
        }
        return std::string();
    };
    EXPECT_EQ(validation_error("CREATE TABLE t (a INT);--"), std::string());
    EXPECT_EQ(validation_error("--"), std::string("database migration SQL must not be empty"));
    EXPECT_EQ(validation_error("SELECT 1;--x"), std::string("database migration must contain exactly one SQL statement"));
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_migrator_rejects_unrepresentable_postgresql_lock_timeout_before_connecting) {
    const migrator_loop loop;
    const auto config = ruvia::db_config{.driver_ = ruvia::db_driver::postgresql};
    for (const auto timeout : {ruvia::timeout_duration(std::chrono::duration<std::uint64_t, std::milli>{std::numeric_limits<std::uint64_t>::max()}), ruvia::timeout_duration(std::chrono::milliseconds{std::int64_t{std::numeric_limits<std::int32_t>::max()} + 1})}) {
        const ruvia::db_migrator_options options{.lock_timeout_ = timeout};
        EXPECT_THROW((void)ruvia::db_migrator(loop.loop(), config, options), std::invalid_argument);
    }
}
#endif

TEST(Ruvia, db_migrator_rejects_invalid_and_overlong_history_table_names) {
    const migrator_loop loop;
    for (const auto driver : database_drivers) {
        const auto config = ruvia::db_config{.driver_ = driver};
        const std::string overlong(driver == ruvia::db_driver::postgresql ? 64U : 65U, 'a');
        EXPECT_THROW((void)ruvia::db_migrator(loop.loop(), config, {.table_ = "invalid-table-name"}), std::invalid_argument);
        EXPECT_THROW((void)ruvia::db_migrator(loop.loop(), config, {.table_ = overlong}), std::invalid_argument);
    }
}

TEST(Ruvia, db_migrator_rejects_nul_bytes_in_credentials) {
    using namespace std::string_literals;
    const migrator_loop loop;
    for (const auto field : {&ruvia::db_config::username_, &ruvia::db_config::password_, &ruvia::db_config::database_}) {
        auto config = test_db_config();
        config.tls_.mode_ = ruvia::client_tls_mode::disabled;
        config.*field = "app\0suffix"s;
        EXPECT_TRUE(throws_on([&] {
            (void)ruvia::db_migrator(loop.loop(), config, {});
        }));
    }
}

TEST(Ruvia, database_config_rejects_non_host_dns_inputs) {
    const migrator_loop loop;
    for (const std::string_view host : {std::string_view("bad_name"), std::string_view("1.2.3.999"), std::string_view("host..example"), std::string_view("-host.example")}) {
        auto config = test_db_config();
        config.host_ = host;
        config.tls_.mode_ = ruvia::client_tls_mode::disabled;
        EXPECT_TRUE(throws_on([&] {
            (void)ruvia::db_migrator(loop.loop(), config, {});
        }));
    }
}

namespace db_migration_live_tests {

class migration_live_test : public ::testing::TestWithParam<ruvia::db_driver> {
protected:
    void SetUp() override {
        config_.driver_ = GetParam();
        const auto* env = config_.driver_ == ruvia::db_driver::postgresql ? "MIGRATION_PG_PORT" : "MIGRATION_MARIA_PORT";
        const auto port = ruvia::test::backend_port(env);
        if (!port) {
            GTEST_SKIP() << "Set " << env << " to the isolated migration integration database port";
        }
        config_.port_ = ruvia::port_number(*port);
    }

    void TearDown() override {
        if (!drop_sql_.empty()) {
            reset_tables(drop_sql_);
        }
    }

    ruvia::db_migration_report migrate(std::span<const ruvia::db_migration> plan) const {
        // DDL on the real server may wait on storage; the test checks migration
        // order and persistence, not the latency of an uncontended statement.
        return ruvia::db_migrator::run(config_, plan, {.table_ = history_, .lock_timeout_ = std::chrono::seconds(2)}, {.timeout_ = std::chrono::seconds(30)});
    }

    void expect_report(std::span<const ruvia::db_migration> plan, std::initializer_list<std::string_view> applied, std::initializer_list<std::string_view> skipped) const {
        const auto report = migrate(plan);
        EXPECT_TRUE(std::ranges::equal(report.applied(), applied));
        EXPECT_TRUE(std::ranges::equal(report.skipped(), skipped));
        EXPECT_EQ(report.changed(), applied.size() != 0);
    }

    void expect_amounts(std::initializer_list<int> amounts) const {
        use_database([&](ruvia::db_executor& db) -> ruvia::task<void> {
            const auto rows = co_await db.query("SELECT amount FROM " + items_ + " ORDER BY id");
            EXPECT_EQ(rows.size(), amounts.size());
            if (rows.size() == amounts.size()) {
                std::size_t index = 0;
                for (const auto amount : amounts) {
                    EXPECT_EQ(rows[index++][0].as<int>(), amount);
                }
            }
        });
    }

    template <typename callback_type>
    void use_database(callback_type&& callback) const {
        using namespace ruvia;
        test::run_db_client(config_, {}, [&](db_client& connected) -> task<void> {
            auto db = connected.executor();
            if (config_.driver_ == db_driver::mariadb) {
                // Only the migration connection is under test; inspection and
                // cleanup must work with either server autocommit default.
                (void)co_await db.execute("SET SESSION autocommit = 1");
            }
            co_await callback(db);
        });
    }

    void reset_tables(std::string drop_sql) {
        drop_sql_ = std::move(drop_sql);
        use_database([&](ruvia::db_executor& db) -> ruvia::task<void> {
            (void)co_await db.execute(drop_sql_);
        });
    }

    void reset_lifecycle_tables() {
        reset_tables("DROP TABLE IF EXISTS " + items_ + ", " + history_);
    }

    ruvia::db_config config_{.username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .database_ = "ruvia"};
    // Permanent objects shared by every process using the same database.
    const std::string items_ = ruvia::test::isolated_name("ruvia_test_lifecycle_items");
    const std::string history_ = ruvia::test::isolated_name("ruvia_test_lifecycle_history");

private:
    std::string drop_sql_;
};

TEST_P(migration_live_test, preserves_committed_batches_across_failed_and_repeated_startups) {
    using namespace ruvia;
    reset_lifecycle_tables();
    const std::array plan{
        db_migration{{.id_ = "z_create", .sql_ = "CREATE TABLE " + items_ + " (id INT PRIMARY KEY, amount INT NOT NULL)"}},
        db_migration{{.id_ = "a_seed", .sql_ = "INSERT INTO " + items_ + " VALUES (1, 10)"}},
        db_migration{{.id_ = "b_extend", .sql_ = "INSERT INTO " + items_ + " VALUES (2, 20)"}},
        db_migration{{.id_ = "c_finalize", .sql_ = "INSERT INTO " + items_ + " VALUES (3, 30)"}},
    };
    expect_report({}, {}, {});
    expect_report(std::span(plan).first(2), {"z_create", "a_seed"}, {});

    auto failed_plan = plan;
    failed_plan[2] = db_migration{{.id_ = "b_extend", .sql_ = "INSERT INTO " + items_ + " VALUES (2, 20), (1, 99)"}};
    try {
        (void)migrate(failed_plan);
        FAIL() << "A migration violating a primary key unexpectedly succeeded";
    } catch (const db_error& error) {
        EXPECT_EQ(error.code(), backend_error_code::command_failed);
        EXPECT_EQ(error.sqlstate(), GetParam() == db_driver::postgresql ? "23505" : "23000");
    }
    expect_amounts({10});

    expect_report(plan, {"b_extend", "c_finalize"}, {"z_create", "a_seed"});
    expect_report({}, {}, {});
    expect_report(plan, {}, {"z_create", "a_seed", "b_extend", "c_finalize"});

    const db_migration added{{.id_ = "d_new", .sql_ = "INSERT INTO " + items_ + " VALUES (4, 40)"}};
    const std::array too_early{plan[0], added, plan[1], plan[2], plan[3]};
    EXPECT_THROW((void)migrate(too_early), std::runtime_error);
    const std::array incomplete_plan{plan[0], plan[2], plan[3], added};
    EXPECT_THROW((void)migrate(incomplete_plan), std::runtime_error);
    expect_amounts({10, 20, 30});
    expect_report(plan, {}, {"z_create", "a_seed", "b_extend", "c_finalize"});
}

TEST_P(migration_live_test, preserves_successful_ddl_before_a_rejected_migration) {
    using namespace ruvia;
    reset_lifecycle_tables();
    std::array plan{
        db_migration{{.id_ = "z_create", .sql_ = "CREATE TABLE " + items_ + " (id INT PRIMARY KEY, amount INT NOT NULL)"}},
        db_migration{{.id_ = "a_seed", .sql_ = "INSERT INTO " + items_ + " VALUES (1, 10)"}},
        db_migration{{.id_ = "z_add_total", .sql_ = "ALTER TABLE " + items_ + " ADD COLUMN total INT NOT NULL DEFAULT 20"}},
        db_migration{{.id_ = "a_set_default", .sql_ = "ALTER TABLE " + items_ + " ADD COLUMN total INT"}},
        db_migration{{.id_ = "b_append", .sql_ = "INSERT INTO " + items_ + " (id, amount) VALUES (2, 40)"}},
    };
    const auto expect_rows = [&](std::initializer_list<std::array<int, 3>> expected) {
        use_database([&](db_executor& db) -> task<void> {
            const auto rows = co_await db.query("SELECT id, amount, total FROM " + items_ + " ORDER BY id");
            EXPECT_EQ(rows.size(), expected.size());
            if (rows.size() == expected.size()) {
                std::size_t index = 0;
                for (const auto& values : expected) {
                    const auto& row = rows[index++];
                    for (std::size_t column = 0; column < values.size(); ++column) {
                        EXPECT_EQ(row[column].as<int>(), values[column]);
                    }
                }
            }
        });
    };

    const auto baseline = std::span(plan).first(2);
    expect_report(baseline, {"z_create", "a_seed"}, {});
    expect_report(baseline, {}, {"z_create", "a_seed"});
    expect_amounts({10});

    try {
        (void)migrate(plan);
        FAIL() << "Adding a duplicate column unexpectedly succeeded";
    } catch (const db_error& error) {
        EXPECT_EQ(error.code(), backend_error_code::command_failed);
        EXPECT_EQ(error.driver(), GetParam());
        const bool maria = GetParam() == db_driver::mariadb;
        EXPECT_EQ(error.sqlstate(), maria ? "42S21" : "42701");
        if (maria) {
            EXPECT_EQ(error.vendor_code(), 1060);
        }
    }
    // The successful ADD COLUMN and its record survive. The rejected DDL
    // has no record, and the following INSERT must not have run.
    expect_rows({{1, 10, 20}});
    expect_report(std::span(plan).first(3), {}, {"z_create", "a_seed", "z_add_total"});

    plan[3] = db_migration{{.id_ = "a_set_default", .sql_ = "ALTER TABLE " + items_ + " ALTER COLUMN total SET DEFAULT 30"}};
    expect_report(plan, {"a_set_default", "b_append"}, {"z_create", "a_seed", "z_add_total"});
    expect_report(plan, {}, {"z_create", "a_seed", "z_add_total", "a_set_default", "b_append"});
    expect_rows({{1, 10, 20}, {2, 40, 30}});
}

struct migration_gate_sql final {
    std::string acquire_;
    std::string migration_;
    std::string waiters_;
};

// The gate is named for this process. The PostgreSQL total counts only the
// first deployer (waiting on the gate) and sessions blocked by it, so other
// processes' advisory waits on the same server stay out of the count.
// MariaDB scopes the migration lock to the database, so its total still
// counts every user-lock waiter in that database.
[[nodiscard]] migration_gate_sql make_migration_gate(bool postgres) {
    const auto gate = ruvia::test::isolated_name("ruvia_test_lifecycle_gate");
    if (postgres) {
        auto migration = "DO $$ BEGIN PERFORM pg_advisory_lock(hashtext($g$" + gate + "$g$)); END $$";
        auto waiters = "SELECT COUNT(*), COUNT(CASE WHEN query = '" + migration +
            "' THEN 1 END) "
            "FROM pg_stat_activity WHERE datname = current_database() AND wait_event = 'advisory' AND (query = '" +
            migration + "' OR pg_blocking_pids(pid) && ARRAY(SELECT pid FROM pg_stat_activity WHERE query = '" + migration + "'))";
        return {.acquire_ = "SELECT pg_advisory_lock(hashtext($g$" + gate + "$g$))", .migration_ = std::move(migration), .waiters_ = std::move(waiters)};
    }
    return {
        .acquire_ = "SELECT GET_LOCK('" + gate + "', 5)",
        .migration_ = "DO GET_LOCK('" + gate + "', 5)",
        .waiters_ = "SELECT COUNT(*), COUNT(CASE WHEN INFO = 'DO GET_LOCK(''" + gate +
            "'', 5)' THEN 1 END) "
            "FROM information_schema.PROCESSLIST WHERE DB = DATABASE() AND STATE = 'User lock'",
    };
}

[[nodiscard]] ruvia::task<std::optional<std::uint64_t>> count_migration_gate_waiters(ruvia::db_executor& db, std::string_view sql, std::uint64_t total) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
    do {
        const auto rows = co_await db.query(sql);
        if (rows[0][0].as<std::uint64_t>() == total) {
            co_return rows[0][1].as<std::uint64_t>();
        }
        (void)co_await ruvia::sleep_for(db.worker(), std::chrono::milliseconds(10));
    } while (std::chrono::steady_clock::now() < deadline);
    co_return std::nullopt;
}

TEST_P(migration_live_test, serializes_deployers_and_releases_session_locks) {
    using namespace ruvia;
    const auto queue_history = ruvia::test::isolated_name("ruvia_test_queue_history");
    reset_tables("DROP TABLE IF EXISTS " + queue_history);
    const bool postgres = GetParam() == db_driver::postgresql;
    const auto sql = make_migration_gate(postgres);
    const std::array plan{db_migration{{.id_ = "take_gate", .sql_ = sql.migration_}}};
    auto first_config = config_;
    first_config.command_timeout_ = std::chrono::seconds(5);
    auto second_config = first_config;
    if (postgres) {
        // libpq defaults to the username, so both runs reach the same database.
        second_config.database_.clear();
    }
    const auto migrate_plan = [&](const db_config& config) {
        return db_migrator::run(config, plan, {.table_ = queue_history, .lock_timeout_ = std::chrono::seconds(5)}, {.timeout_ = std::chrono::seconds(6)});
    };
    const auto acquire_gate = [&](db_executor& db) -> task<void> {
        const auto rows = co_await db.query(sql.acquire_);
        if (!postgres) {
            EXPECT_EQ(rows[0][0].as<bool>(), true);
        }
    };

    std::future<db_migration_report> first;
    std::future<db_migration_report> second;
    use_database([&](db_executor& db) -> task<void> {
        co_await acquire_gate(db);
        first = std::async(std::launch::async, [&] {
            return migrate_plan(first_config);
        });
        EXPECT_EQ(co_await count_migration_gate_waiters(db, sql.waiters_, 1), std::uint64_t{1});
        second = std::async(std::launch::async, [&] {
            return migrate_plan(second_config);
        });
        // The first waits for this session's gate. The second must wait for
        // the first's migration lock rather than start executing the plan.
        EXPECT_EQ(co_await count_migration_gate_waiters(db, sql.waiters_, 2), std::uint64_t{1});
    });  // Closing the gate session lets the first deployer finish.

    constexpr std::array expected{std::string_view("take_gate")};
    const auto applied = first.get();
    EXPECT_TRUE(std::ranges::equal(applied.applied(), expected));
    EXPECT_TRUE(applied.skipped().empty());
    const auto skipped = second.get();
    EXPECT_TRUE(skipped.applied().empty());
    EXPECT_TRUE(std::ranges::equal(skipped.skipped(), expected));
    // The first deployer never explicitly unlocked the gate it took. Its
    // dedicated session ending must make that lock available again.
    use_database(acquire_gate);
}

INSTANTIATE_TEST_SUITE_P(database, migration_live_test, ::testing::ValuesIn(database_drivers), [](const auto& param_info) {
    return param_info.param == ruvia::db_driver::postgresql ? "PostgreSQL" : "MariaDB";
});

}  // namespace db_migration_live_tests

namespace db_statement_io_tests {

enum class statement_kind : std::uint8_t { query,
    execute,
    stream };

ruvia::task<void> run_statement(ruvia::db_executor& executor, statement_kind kind) {
    switch (kind) {
        case statement_kind::query:
            (void)co_await executor.query("SELECT v");
            break;
        case statement_kind::execute:
            (void)co_await executor.execute("SELECT v");
            break;
        case statement_kind::stream: {
            auto stream = co_await executor.query_stream("SELECT v");
            while (co_await stream.read()) {
            }
            break;
        }
    }
}

// `peer` answers "before" and then ends the session while the pool holds it
// idle; it answers "after" on the next connection.
void check_session_ended_while_idle(ruvia::test::backend_startup_peer& peer, ruvia::db_driver driver) {
    using namespace ruvia;
    auto config = peer.config();
    config.driver_ = driver;
    std::string before{};
    std::optional<std::error_code> code;
    std::string after{};
    test::run_db_client(config, {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const auto first = co_await executor.query("SELECT v FROM before");
        before = first.front().at("v").as<std::string_view>().value_or("");
        peer.wait_for_idle_close();
        // The peer has closed its end; give its FIN the loopback hop to this
        // worker's socket before the next lease looks at it.
        (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(50));
        try {
            const auto second = co_await executor.query("SELECT v FROM after");
            after = second.front().at("v").as<std::string_view>().value_or("");
        } catch (const db_error& error) {
            code = error.code();
        }
    });
    EXPECT_TRUE(before == "before");
    EXPECT_TRUE(!code.has_value());
    EXPECT_TRUE(after == "after");
    EXPECT_EQ(peer.startups(), std::size_t{2});
}

// The peer drops the connection after the first row of a row set. Every
// statement shape must report that as an I/O failure: neither as caller misuse
// ("requires row-producing SQL"), nor -- for execute() -- as success.
TEST(Ruvia, db_connection_lost_mid_result_is_an_io_error) {
    using namespace ruvia;
    for (const auto driver : database_drivers) {
        for (const auto kind : {statement_kind::query, statement_kind::execute, statement_kind::stream}) {
            std::optional<std::error_code> code;
            test::with_connected_db_client(driver, [&](db_client& client) -> task<void> {
                auto executor = client.executor();
                try {
                    co_await run_statement(executor, kind);
                } catch (const db_error& error) {
                    code = error.code();
                }
            }, test::backend_startup_peer::after_startup::drop_mid_result);
            EXPECT_TRUE(code == backend_error_code::io_error);
        }
    }
}

// The server ends a pooled session while the pool holds it idle (PostgreSQL
// idle_session_timeout or pg_terminate_backend, MariaDB wait_timeout or KILL).
// The next lease looks at the connection before sending anything, reconnects,
// and the statement succeeds on the new session.
TEST(Ruvia, db_session_ended_while_idle_reconnects_before_the_next_statement) {
    using peer_type = ruvia::test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("before")}), .close_after_ = true}, {.rows_ = std::vector<std::string>({std::string("after")})}}));
        check_session_ended_while_idle(peer, ruvia::db_driver::postgresql);
    }
#endif
#ifdef RUVIA_ENABLE_MARIADB
    {
        peer_type peer(std::vector<peer_type::maria_reply>({{.rows_ = std::vector<std::string>({std::string("before")}), .close_after_ = true}, {.rows_ = std::vector<std::string>({std::string("after")})}}), peer_type::after_startup::reaccept);
        check_session_ended_while_idle(peer, ruvia::db_driver::mariadb);
    }
#endif
}

#ifdef RUVIA_ENABLE_POSTGRESQL
// A statement the server rejected leaves the connection in sync. The peer
// accepts one connection, so the next statement succeeding proves the pool
// kept it rather than reconnecting.
TEST(Ruvia, db_rejected_statement_keeps_the_pooled_connection) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.error_ = std::string("duplicate key value violates unique constraint"), .sql_state_ = std::string("23505")}, {.rows_ = std::vector<std::string>({std::string("kept")})}}));
    std::optional<std::error_code> code;
    std::string sql_state{};
    std::string kept{};
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        try {
            (void)co_await executor.execute("INSERT INTO jobs (key) VALUES ('a')");
        } catch (const db_error& error) {
            code = error.code();
            sql_state = error.sqlstate().value_or("");
        }
        const auto rows = co_await executor.query("SELECT v FROM records");
        kept = rows.front().at("v").as<std::string_view>().value_or("");
    });
    EXPECT_TRUE(code == backend_error_code::command_failed);
    EXPECT_TRUE(sql_state == "23505");
    EXPECT_TRUE(kept == "kept");
    EXPECT_EQ(peer.postgres_parses().size(), std::size_t{2});
}

// The server's text for a rejected statement can quote the row it refused;
// the error names it by SQLSTATE (and errno) without that text.
TEST(Ruvia, db_postgresql_statement_error_omits_server_text) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.error_ = std::string("duplicate key value violates unique constraint for secret@example.com"), .sql_state_ = std::string("23505")}}));
    std::optional<std::error_code> code;
    std::string sql_state{};
    std::string message{};
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        try {
            (void)co_await executor.execute("INSERT INTO users (email) VALUES ($1)", std::string("secret@example.com"));
        } catch (const db_error& error) {
            code = error.code();
            sql_state = error.sqlstate().value_or("");
            message = error.what();
        }
    });
    EXPECT_TRUE(code == backend_error_code::command_failed);
    EXPECT_TRUE(sql_state == "23505");
    EXPECT_TRUE(message.find("[sqlstate=23505]") != std::string::npos);
    EXPECT_TRUE(message.find("secret@example.com") == std::string::npos);
    EXPECT_TRUE(message.find("duplicate key") == std::string::npos);
}

// A statement that fails inside a transaction fails the transaction, and the
// pool rolls it back on the kept connection before the next caller gets it.
TEST(Ruvia, db_rejected_transaction_statement_rolls_back_on_the_kept_connection) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.status_ = 'E', .error_ = std::string("syntax error at or near \"SELEC\"")}, {.column_ = std::string(""), .command_ = std::string("ROLLBACK")}, {.rows_ = std::vector<std::string>({std::string("after")})}}));
    std::optional<std::error_code> code;
    bool transaction_failed = false;
    std::string after{};
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        co_await executor.in_transaction([&](db_transaction& transaction) -> task<void> {
            try {
                (void)co_await transaction.query("SELEC v FROM records");
            } catch (const db_error& error) {
                code = error.code();
            }
            transaction_failed = !transaction.active();
        });
        const auto rows = co_await executor.query("SELECT v FROM records");
        after = rows.front().at("v").as<std::string_view>().value_or("");
    });
    EXPECT_TRUE(code == backend_error_code::command_failed);
    EXPECT_TRUE(transaction_failed);
    EXPECT_TRUE(after == "after");
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{4});
    if (statements.size() == 4) {
        EXPECT_TRUE(statements[2].sql_ == "ROLLBACK");
    }
}

// A COPY result leaves the connection in COPY state with no ReadyForQuery to
// drain to, so the statement fails at once and the pool closes the slot: the
// next statement runs on a fresh connection.
TEST(Ruvia, db_copy_result_fails_the_statement_and_closes_the_connection) {
    using namespace ruvia;
    using direction = test::backend_startup_peer::postgres_copy_direction;
    for (const auto copy : {direction::input, direction::output}) {
        for (const auto kind : {statement_kind::query, statement_kind::execute}) {
            test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.copy_ = copy}, {.rows_ = std::vector<std::string>({std::string("fresh")})}}));
            std::optional<std::error_code> code;
            std::string fresh{};
            test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
                auto executor = connected.executor();
                const auto sql = copy == direction::input ? "COPY records FROM STDIN" : "COPY records TO STDOUT";
                try {
                    if (kind == statement_kind::query) {
                        (void)co_await executor.query(sql);
                    } else {
                        (void)co_await executor.execute(sql);
                    }
                } catch (const db_error& error) {
                    code = error.code();
                }
                const auto rows = co_await executor.query("SELECT v FROM records");
                fresh = rows.front().at("v").as<std::string_view>().value_or("");
            });
            EXPECT_TRUE(code == backend_error_code::protocol_error);
            EXPECT_TRUE(fresh == "fresh");
            EXPECT_EQ(peer.startups(), std::size_t{2});
            EXPECT_EQ(peer.postgres_parses().size(), std::size_t{2});
        }
    }
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
// The text and the prepared protocol both leave out the server's text for a
// rejected statement, which can quote the row it refused.
TEST(Ruvia, db_mariadb_statement_error_omits_server_text) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    const peer_type::maria_reply duplicate{.column_ = std::string(""), .error_ = std::string("Duplicate entry 'secret@example.com' for key 'email'"), .code_ = 1062, .sql_state_ = std::string("23000")};
    peer_type peer(std::vector<peer_type::maria_reply>({duplicate, duplicate}), peer_type::after_startup::idle);
    auto config = peer.config();
    config.driver_ = db_driver::mariadb;
    std::vector<std::string> messages;
    std::vector<std::optional<std::int64_t>> native_codes;
    std::vector<std::string> sql_states;
    test::run_db_client(config, {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        const auto record = [&](const db_error& error) {
            messages.emplace_back(error.what());
            native_codes.push_back(error.vendor_code());
            sql_states.emplace_back(error.sqlstate().value_or(""));
        };
        try {
            (void)co_await executor.execute("INSERT INTO users (email) VALUES ('secret@example.com')");
        } catch (const db_error& error) {
            record(error);
        }
        try {
            (void)co_await executor.execute("INSERT INTO users (email) VALUES (?)", std::string("secret@example.com"));
        } catch (const db_error& error) {
            record(error);
        }
    });
    ASSERT_EQ(messages.size(), std::size_t{2});
    for (std::size_t i = 0; i < messages.size(); ++i) {
        EXPECT_TRUE(native_codes[i] == std::optional<std::int64_t>(1062));
        EXPECT_TRUE(sql_states[i] == "23000");
        EXPECT_TRUE(messages[i].find("[errno=1062] [sqlstate=23000]") != std::string::npos);
        EXPECT_TRUE(messages[i].find("secret@example.com") == std::string::npos);
        EXPECT_TRUE(messages[i].find("Duplicate entry") == std::string::npos);
    }
}
#endif

}  // namespace db_statement_io_tests

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace db_pg_prepared_cache_tests {

constexpr std::string_view cached_sql = "SELECT v FROM records WHERE id = $1";

template <typename param_type>
ruvia::task<std::string> first_value(ruvia::db_executor& executor, param_type param) {
    const ruvia::db_rows rows = co_await executor.query(cached_sql, param);
    co_return std::string(rows.front().at("v").as<std::string_view>().value_or(""));
}

using parameter_values = std::vector<std::optional<std::string>>;

// A statement runs unnamed on its first use, is parsed as a named statement on
// its second, and is bound by name afterwards. The server fixes parameter
// types at Parse, so the same SQL with a differently typed parameter is a
// separate statement.
TEST(Ruvia, db_postgresql_repeated_statement_is_parsed_once_per_connection) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.rows_ = std::vector<std::string>({std::string("c")})}, {.rows_ = std::vector<std::string>({std::string("d")})}, {.rows_ = std::vector<std::string>({std::string("e")})}, {.rows_ = std::vector<std::string>({std::string("f")})}}));
    std::vector<std::string> values{};
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        for (const std::int64_t id : {1, 2, 3}) {
            values.push_back(co_await first_value(executor, id));
        }
        for (const double id : {1.5, 2.5, 3.5}) {
            values.push_back(co_await first_value(executor, id));
        }
    });
    EXPECT_TRUE((values == std::vector<std::string>({std::string("a"), std::string("b"), std::string("c"), std::string("d"), std::string("e"), std::string("f")})));
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{4});
    if (statements.size() == 4) {
        for (const auto& statement : statements) {
            EXPECT_TRUE(statement.sql_ == cached_sql);
        }
        const auto be_i64 = [](std::int64_t value) {
            std::string encoded(8, '\0');
            for (std::size_t i = 0; i < 8; ++i) {
                encoded[i] = static_cast<char>((static_cast<std::uint64_t>(value) >> ((7U - i) * 8U)) & 0xffU);
            }
            return encoded;
        };
        EXPECT_TRUE((statements[0].parameter_types_ == std::vector<std::uint32_t>({20})));
        EXPECT_TRUE((statements[0].parameter_values_ == parameter_values({be_i64(1)})));
        EXPECT_TRUE((statements[1].parameter_types_ == std::vector<std::uint32_t>({20})));
        EXPECT_TRUE((statements[1].parameter_values_ == parameter_values({be_i64(2), be_i64(3)})));
        EXPECT_TRUE((statements[2].parameter_types_ == std::vector<std::uint32_t>({701})));
        EXPECT_TRUE((statements[3].parameter_types_ == std::vector<std::uint32_t>({701})));
        EXPECT_EQ(statements[3].parameter_values_.size(), std::size_t{2});
    }
}

// Outside a transaction block, a cached statement the server lost (DEALLOCATE,
// DISCARD) or whose cached plan changed result type fails before it runs, so
// it runs once more without the caller seeing the failure.
TEST(Ruvia, db_postgresql_stale_cached_statement_is_retried) {
    using namespace ruvia;
    struct stale_case final {
        std::string_view sql_state_;
        std::string_view routine_;
    };
    for (const auto stale : {stale_case{"0A000", "RevalidateCachedQuery"}, stale_case{"26000", "FetchPreparedStatement"}}) {
        test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.error_ = std::string("stale statement"), .sql_state_ = std::string(stale.sql_state_), .routine_ = std::string(stale.routine_)}, {.rows_ = std::vector<std::string>({std::string("c")})}}));
        std::vector<std::string> values{};
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            auto executor = connected.executor();
            for (int use = 0; use < 3; ++use) {
                values.push_back(co_await first_value(executor, std::int64_t{1}));
            }
        });
        EXPECT_TRUE((values == std::vector<std::string>({std::string("a"), std::string("b"), std::string("c")})));
        // Unnamed, named, and the retry parsing the statement again.
        EXPECT_EQ(peer.postgres_parses().size(), std::size_t{3});
        EXPECT_EQ(peer.startups(), std::size_t{1});
    }
}

// Inside a transaction block the failure has aborted the transaction, so it
// reaches the caller; the stale statement is parsed again on its next use.
TEST(Ruvia, db_postgresql_stale_statement_in_transaction_fails_and_is_parsed_again) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("BEGIN"), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("a")}), .status_ = 'T'}, {.rows_ = std::vector<std::string>({std::string("b")}), .status_ = 'T'}, {.status_ = 'E', .error_ = std::string("cached plan must not change result type"), .sql_state_ = std::string("0A000"), .routine_ = std::string("RevalidateCachedQuery")}, {.column_ = std::string(""), .command_ = std::string("ROLLBACK")}, {.rows_ = std::vector<std::string>({std::string("c")})}}));
    std::string sql_state{};
    bool transaction_failed = false;
    std::string after{};
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        co_await executor.in_transaction([&](db_transaction& transaction) -> task<void> {
            for (int use = 0; use < 2; ++use) {
                (void)co_await transaction.query(cached_sql, std::int64_t{1});
            }
            try {
                (void)co_await transaction.query(cached_sql, std::int64_t{1});
            } catch (const db_error& error) {
                sql_state = error.sqlstate().value_or("");
            }
            transaction_failed = !transaction.active();
        });
        after = co_await first_value(executor, std::int64_t{1});
    });
    EXPECT_TRUE(sql_state == "0A000");
    EXPECT_TRUE(transaction_failed);
    EXPECT_TRUE(after == "c");
    const auto statements = peer.postgres_parses();
    EXPECT_EQ(statements.size(), std::size_t{5});
    if (statements.size() == 5) {
        EXPECT_TRUE(statements[3].sql_ == "ROLLBACK");
        EXPECT_TRUE(statements[4].sql_ == cached_sql);
    }
}

// The same SQLSTATE raised while the statement runs is the statement's own
// failure: it is reported, not retried, and the statement is parsed again on
// its next use.
TEST(Ruvia, db_postgresql_stale_sql_state_raised_by_the_statement_is_not_retried) {
    using namespace ruvia;
    test::backend_startup_peer peer(test::backend_startup_peer::protocol::postgresql, false, test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("a")})}, {.rows_ = std::vector<std::string>({std::string("b")})}, {.error_ = std::string("not supported"), .sql_state_ = std::string("0A000"), .routine_ = std::string("ExecInitNode")}, {.rows_ = std::vector<std::string>({std::string("c")})}}));
    std::optional<std::error_code> code;
    std::string after{};
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto executor = connected.executor();
        for (int use = 0; use < 2; ++use) {
            (void)co_await first_value(executor, std::int64_t{1});
        }
        try {
            (void)co_await first_value(executor, std::int64_t{1});
        } catch (const db_error& error) {
            code = error.code();
        }
        after = co_await first_value(executor, std::int64_t{1});
    });
    EXPECT_TRUE(code == backend_error_code::command_failed);
    EXPECT_TRUE(after == "c");
    EXPECT_EQ(peer.postgres_parses().size(), std::size_t{3});
}

}  // namespace db_pg_prepared_cache_tests
#endif

namespace database_tls_tests {

class handshake_peer final {
public:
    handshake_peer(asio::ssl::context& tls, bool maria) :
        acceptor_(io_, {asio::ip::address_v4::loopback(), 0}),
        stream_(io_, tls),
        deadline_(io_, std::chrono::seconds(5)),
        maria_(maria),
        port_(acceptor_.local_endpoint().port()) {
        deadline_.async_wait([this](const std::error_code& error) {
            if (!error) {
                close();
            }
        });
        done_ = asio::co_spawn(io_, serve(), asio::use_future);
        thread_ = std::thread([this] {
            io_.run();
        });
    }
    ~handshake_peer() {
        asio::post(io_, [this] {
            close();
        });
        thread_.join();
    }
    [[nodiscard]] std::uint16_t port() const noexcept {
        return port_;
    }
    [[nodiscard]] bool received_application_data() {
        done_.get();
        return received_;
    }

private:
    void close() noexcept {
        std::error_code ignored;
        acceptor_.close(ignored);
        stream_.next_layer().close(ignored);
        deadline_.cancel();
    }
    asio::awaitable<void> serve() {
        struct cleanup final {
            handshake_peer& peer_;
            ~cleanup() {
                peer_.close();
            }
        } guard{*this};
        co_await acceptor_.async_accept(stream_.next_layer(), asio::use_awaitable);
        if (maria_) {
            std::string greeting(1, '\x0a');
            greeting.append("8.0.0-test", 11);
            greeting.append("\x01\0\0\0", 4);
            greeting.append("12345678\0", 9);
            greeting.append("\x05\xaa", 2);
            greeting.push_back('\x2d');
            greeting.append("\x02\0", 2);
            greeting.push_back('\x0a');
            greeting.push_back('\0');
            greeting.push_back('\x15');
            greeting.append(10, '\0');
            greeting.append("abcdefghijkl\0", 13);
            greeting.append("mysql_native_password", 22);
            std::string packet(1, static_cast<char>(greeting.size()));
            packet.append(3, '\0');
            packet.append(greeting);
            co_await asio::async_write(stream_.next_layer(), asio::buffer(packet), asio::use_awaitable);
            std::array<unsigned char, 4> header{};
            co_await asio::async_read(stream_.next_layer(), asio::buffer(header), asio::use_awaitable);
            const auto size = std::size_t{header[0]} | (std::size_t{header[1]} << 8) | (std::size_t{header[2]} << 16);
            if (size != 32) {
                throw std::runtime_error("expected MariaDB SSLRequest");
            }
            std::vector<unsigned char> request(size);
            co_await asio::async_read(stream_.next_layer(), asio::buffer(request), asio::use_awaitable);
        } else {
            std::array<unsigned char, 8> request{};
            co_await asio::async_read(stream_.next_layer(), asio::buffer(request), asio::use_awaitable);
            constexpr std::array<unsigned char, 8> expected{0, 0, 0, 8, 4, 210, 22, 47};
            if (request != expected) {
                throw std::runtime_error("expected PostgreSQL SSLRequest");
            }
            co_await asio::async_write(stream_.next_layer(), asio::buffer("S", 1), asio::use_awaitable);
        }
        std::error_code error;
        co_await stream_.async_handshake(asio::ssl::stream_base::server, asio::redirect_error(asio::use_awaitable, error));
        if (error) {
            co_return;
        }
        std::array<char, 4> length{};
        const auto size = co_await asio::async_read(stream_, asio::buffer(length), asio::redirect_error(asio::use_awaitable, error));
        received_ = !error && size == length.size();
    }
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::ssl::stream<asio::ip::tcp::socket> stream_;
    asio::steady_timer deadline_;
    bool maria_;
    std::uint16_t port_;
    bool received_{false};
    std::future<void> done_;
    std::thread thread_;
};

bool sends_startup(ruvia::db_driver driver, const char* reference, const char* common_name, const char* san, std::uint64_t record_limit = std::uint64_t{1} << 23, int version = 0, bool elliptic_curve = false, bool mutual_tls = false, const char* cipher = nullptr, ruvia::tls_version minimum = ruvia::tls_version::tls_1_2) {
    ruvia::test::tls_identity identity(common_name, san, elliptic_curve);
    auto* const context = identity.context_.native_handle();
    if (version != 0) {
        // Only the adversarial test peer relaxes OpenSSL's legacy-signature
        // policy. The database client must retain the production policy.
        SSL_CTX_set_security_level(context, 0);
        if (SSL_CTX_set_min_proto_version(context, version) != 1 || SSL_CTX_set_max_proto_version(context, version) != 1) {
            throw std::runtime_error("cannot pin database test peer TLS version");
        }
    }
    if (cipher != nullptr && SSL_CTX_set_cipher_list(context, cipher) != 1) {
        throw std::runtime_error("cannot pin database test peer cipher");
    }
    if (mutual_tls) {
        if (SSL_CTX_load_verify_locations(context, identity.ca_file_.string().c_str(), nullptr) != 1) {
            throw std::runtime_error("cannot trust database test client identity");
        }
        SSL_CTX_set_verify(context, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    }
    handshake_peer peer(identity.context_, driver == ruvia::db_driver::mariadb);
    ruvia::db_config config{.driver_ = driver, .host_ = "127.0.0.1", .port_ = peer.port(), .username_ = "test", .database_ = "test"};
    config.tls_.ca_file_ = identity.ca_file_;
    config.tls_.minimum_version_ = minimum;
    if (mutual_tls) {
        // libpq rejects client private keys readable by group/other users;
        // the generic server identity fixture does not restrict its key file.
        std::filesystem::permissions(identity.private_key_file(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
        config.tls_.identity_ = ruvia::tls_identity_config{.certificate_chain_file_ = identity.ca_file_, .private_key_file_ = identity.private_key_file()};
    }
    if (driver == ruvia::db_driver::postgresql) {
        config.tls_.server_name_ = reference;
    }
    config.tls_.max_outgoing_records_ = record_limit;
    config.connect_timeout_ = std::chrono::seconds(3);
    bool connect_failed = false;
    try {
        ruvia::db_migrator::run(config, {});
    } catch (const ruvia::db_error& error) {
        connect_failed = error.code() == ruvia::backend_error_code::connect_failed;
    }
    if (!connect_failed) {
        throw std::runtime_error("test peer must end the database startup");
    }
    return peer.received_application_data();
}

void checks_protocol_floor(ruvia::db_driver driver) {
    constexpr auto limit = std::uint64_t{1} << 23;
    for (const bool elliptic_curve : {false, true}) {
        SCOPED_TRACE(elliptic_curve ? "ECDSA" : "RSA");
        EXPECT_TRUE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", limit, TLS1_2_VERSION, elliptic_curve));
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "127.0.0.1", "", limit, TLS1_2_VERSION, elliptic_curve));
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.2", limit, TLS1_2_VERSION, elliptic_curve));
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", 1, TLS1_2_VERSION, elliptic_curve));
        // RFC 8996 §2-3: TLS 1.0 and 1.1 are never negotiated.
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", limit, TLS1_VERSION, elliptic_curve));
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", limit, TLS1_1_VERSION, elliptic_curve));
        EXPECT_TRUE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", limit, TLS1_2_VERSION, elliptic_curve, true));
        const auto* const cbc = elliptic_curve ? "ECDHE-ECDSA-AES128-SHA" : "ECDHE-RSA-AES128-SHA";
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", limit, TLS1_2_VERSION, elliptic_curve, false, cbc));
    }
}

void checks_configured_protocol_floor(ruvia::db_driver driver) {
    for (const auto minimum : {ruvia::tls_version::tls_1_2, ruvia::tls_version::tls_1_3}) {
        for (const int version : {TLS1_2_VERSION, TLS1_3_VERSION}) {
            SCOPED_TRACE(static_cast<int>(minimum));
            SCOPED_TRACE(version);
            EXPECT_EQ(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", std::uint64_t{1} << 23, version, false, false, nullptr, minimum), version >= static_cast<int>(minimum));
        }
    }
}

}  // namespace database_tls_tests

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, postgresql_tls_checks_san_identity_before_sending_startup) {
    using namespace database_tls_tests;
    const auto driver = ruvia::db_driver::postgresql;
    EXPECT_TRUE(!sends_startup(driver, "audit.test", "audit.test", ""));
    EXPECT_TRUE(!sends_startup(driver, "127.0.0.1", "127.0.0.1", ""));
    EXPECT_TRUE(!sends_startup(driver, "127.0.0.1", "other.test", "DNS:127.0.0.1"));
    EXPECT_TRUE(!sends_startup(driver, "audit.test", "audit.test", "DNS:other.test"));
    EXPECT_TRUE(sends_startup(driver, "audit.test", "other.test", "DNS:audit.test"));
    EXPECT_TRUE(sends_startup(driver, "AUDIT.test.", "other.test", "DNS:audit.test"));
    EXPECT_TRUE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1"));
    EXPECT_TRUE(!sends_startup(driver, "audit.test", "other.test", "DNS:audit.test", 1));
}

TEST(Ruvia, postgresql_tls_accepts_1_1_and_rejects_1_0_without_relaxing_identity_or_record_limits) {
    database_tls_tests::checks_protocol_floor(ruvia::db_driver::postgresql);
}

TEST(Ruvia, postgresql_configured_tls_minimum_blocks_startup_on_older_tls) {
    database_tls_tests::checks_configured_protocol_floor(ruvia::db_driver::postgresql);
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, mariadb_tls_checks_ip_san_even_on_loopback_before_authentication) {
    using namespace database_tls_tests;
    const auto driver = ruvia::db_driver::mariadb;
    EXPECT_TRUE(!sends_startup(driver, "127.0.0.1", "127.0.0.1", ""));
    EXPECT_TRUE(!sends_startup(driver, "127.0.0.1", "other.test", "DNS:127.0.0.1"));
    EXPECT_TRUE(!sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.2"));
    EXPECT_TRUE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1"));
    EXPECT_TRUE(!sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", 1));
}

TEST(Ruvia, mariadb_tls_accepts_1_1_and_rejects_1_0_without_relaxing_identity_or_record_limits) {
    database_tls_tests::checks_protocol_floor(ruvia::db_driver::mariadb);
}

TEST(Ruvia, mariadb_configured_tls_minimum_blocks_authentication_on_older_tls) {
    database_tls_tests::checks_configured_protocol_floor(ruvia::db_driver::mariadb);
}
#endif

// Public migration descriptors and options are shared by both SQL backends.

#if defined(RUVIA_ENABLE_POSTGRESQL) || defined(RUVIA_ENABLE_MARIADB)
namespace {

void check_unverifiable_history(ruvia::test::backend_startup_peer& peer, ruvia::db_driver driver, std::span<const ruvia::db_migration> migrations) {
    auto config = peer.config();
    config.driver_ = driver;
    config.username_ = "test";
    config.command_timeout_ = std::chrono::seconds(2);
    bool rejected = false;
    try {
        ruvia::db_migrator::run(config, migrations);
    } catch (const ruvia::db_error&) {
        // A scripted wire error is not evidence of history validation.
        throw;
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    EXPECT_TRUE(rejected);
}

[[nodiscard]] ruvia::db_config scripted_config(ruvia::test::backend_startup_peer& peer, ruvia::db_driver driver) {
    auto config = peer.config();
    config.driver_ = driver;
    config.username_ = "test";
    return config;
}

// Starts one run, waits until the peer holds its lock request, then stops it
// through `stop` (when given) and returns how the run ended. The peer never
// answers the lock, so only the run's own operation can end it.
template <typename lock_requested_type>
[[nodiscard]] std::optional<std::error_code> interrupted_migration(const ruvia::db_config& config, ruvia::operation_options operation, ruvia::stop_source* stop, lock_requested_type lock_requested) {
    const std::array migrations{ruvia::db_migration({.id_ = "001", .sql_ = "CREATE TABLE t(id INT)"})};
    ruvia::worker_pool loops({.loop_count_ = 1});
    const ruvia::db_migrator migrator(loops.loop(0), config);
    auto migration = migrator.migrate(migrations, std::move(operation));
    loops.start();
    auto run = loops.loop(0).submit(std::move(migration)).take_value();
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!lock_requested() && std::chrono::steady_clock::now() < give_up) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(lock_requested());
    if (stop != nullptr) {
        stop->request_stop();
    }
    EXPECT_TRUE(run.wait_for(std::chrono::seconds(5)));
    loops.join();
    try {
        (void)std::move(run).take_value();
    } catch (const ruvia::db_error& error) {
        return error.code();
    }
    return std::nullopt;
}

}  // namespace
#endif

TEST(Ruvia, db_migrator_rejects_sql_with_embedded_nul) {
    bool nul_sql_rejected = false;
    try {
        const std::array<ruvia::db_migration, 1> bad_migrations{{
            ruvia::db_migration{{.id_ = "001", .sql_ = std::string("SELECT 1\0", 9)}},
        }};
        ruvia::db_migrator::run(test_db_config(), bad_migrations);
    } catch (const std::invalid_argument&) {
        nul_sql_rejected = true;
    }
    EXPECT_TRUE(nul_sql_rejected);
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_migrator_rejects_unverifiable_postgresql_history) {
    using peer_type = ruvia::test::backend_startup_peer;
    const std::array migrations{ruvia::db_migration({.id_ = "001", .sql_ = "CREATE TABLE t(id INT)"})};
    for (const bool null : {false, true}) {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("SET")}, {.column_ = std::string("pg_advisory_lock"), .rows_ = std::vector<std::string>({std::string("")})}, {.column_ = std::string(""), .command_ = std::string("RESET")}, {.column_ = std::string(""), .command_ = std::string("CREATE TABLE")}, {.column_ = std::string("?column?"), .type_ = 23, .rows_ = std::vector<std::string>({std::string("1")})}, {.column_ = std::string("checksum"), .rows_ = std::vector<std::string>({std::string("")}), .null_rows_ = std::vector<bool>(1, null)}, {.column_ = std::string(""), .command_ = std::string("UPDATE 1")}, {.column_ = std::string("pg_advisory_unlock"), .type_ = 16, .rows_ = std::vector<std::string>({std::string("t")})}}));
        check_unverifiable_history(peer, ruvia::db_driver::postgresql, migrations);
    }
}

TEST(Ruvia, db_migrator_rejects_postgresql_history_without_a_digest_column) {
    using peer_type = ruvia::test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.column_ = std::string(""), .command_ = std::string("SET")}, {.column_ = std::string("pg_advisory_lock"), .rows_ = std::vector<std::string>({std::string("")})}, {.column_ = std::string(""), .command_ = std::string("RESET")}, {.column_ = std::string(""), .command_ = std::string("CREATE TABLE")}, {.column_ = std::string("?column?"), .type_ = 23}, {.column_ = std::string(""), .command_ = std::string("ALTER TABLE")}, {.column_ = std::string("pg_advisory_unlock"), .type_ = 16, .rows_ = std::vector<std::string>({std::string("t")})}}));
    check_unverifiable_history(peer, ruvia::db_driver::postgresql, {});
}

// The migration lock belongs to the session that took it. A migration that
// leaves that session unfit for sharing -- here an unwrapped BEGIN leaving a
// transaction open -- ends it, and the history row must then fail rather than
// be written on a new session that never held the lock.
TEST(Ruvia, db_migrator_fails_once_its_locked_session_is_lost) {
    using peer_type = ruvia::test::backend_startup_peer;
    const std::array migrations{ruvia::db_migration({.id_ = "001", .sql_ = "BEGIN", .atomicity_ = ruvia::db_migration_atomicity::unwrapped})};
    peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>(
        {std::vector<peer_type::postgres_reply>({{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}}, {.column_ = "", .command_ = "RESET"}, {.column_ = "", .command_ = "CREATE TABLE"}, {.column_ = "?column?", .type_ = 23, .rows_ = {"1"}}, {.column_ = "checksum"}, {.column_ = "count", .type_ = 20, .rows_ = {"0"}}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}}),
            std::vector<peer_type::postgres_reply>(  // A replacement session, which never took the lock.
                {{.column_ = "", .command_ = "INSERT 0 1"}, {.column_ = "pg_advisory_unlock", .type_ = 16, .rows_ = {"t"}}})}));
    auto config = peer.config();
    config.username_ = "test";
    config.command_timeout_ = std::chrono::seconds(2);
    std::optional<std::error_code> failure;
    try {
        ruvia::db_migrator::run(config, migrations);
    } catch (const ruvia::db_error& error) {
        failure = error.code();
    }
    EXPECT_TRUE(failure == ruvia::backend_error_code::io_error);
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// The migrator looks a DNS host up on its loop's blocking pool: a name that
// cannot resolve (RFC 6761 §6.4) fails the lookup, not the configuration.
TEST(Ruvia, db_migrator_looks_up_a_dns_host_on_its_loop_pool) {
    ruvia::db_config config{.driver_ = ruvia::db_driver::postgresql, .host_ = "ruvia-migrator.invalid", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}};
    config.connect_timeout_ = std::chrono::seconds(1);
    bool lookup_failed = false;
    try {
        ruvia::db_migrator::run(config, std::span<const ruvia::db_migration>{});
    } catch (const ruvia::db_error&) {
        lookup_failed = true;
    }
    EXPECT_TRUE(lookup_failed);
}

TEST(Ruvia, db_migrator_applies_and_records_postgresql_migrations_on_the_callers_loop) {
    using peer_type = ruvia::test::backend_startup_peer;
    const std::array migrations{ruvia::db_migration({.id_ = "001", .sql_ = "CREATE TABLE t(id INT)", .atomicity_ = ruvia::db_migration_atomicity::unwrapped})};
    peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>({std::vector<peer_type::postgres_reply>({{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}}, {.column_ = "", .command_ = "RESET"}, {.column_ = "", .command_ = "CREATE TABLE"}, {.column_ = "?column?", .type_ = 23, .rows_ = {"1"}}, {.column_ = "checksum"}, {.column_ = "count", .type_ = 20, .rows_ = {"0"}}, {.column_ = "", .command_ = "CREATE TABLE"}, {.column_ = "", .command_ = "INSERT 0 1"}, {.column_ = "pg_advisory_unlock", .type_ = 16, .rows_ = {"t"}}})}));
    const auto report = ruvia::db_migrator::run(scripted_config(peer, ruvia::db_driver::postgresql), migrations);
    ASSERT_EQ(report.applied().size(), std::size_t{1});
    EXPECT_EQ(report.applied()[0], "001");
    EXPECT_TRUE(report.skipped().empty());
    EXPECT_EQ(peer.startups(), std::size_t{1});
}

// A stop request or deadline ends the run while the backend still holds the
// advisory lock request: the dedicated session closes, which is what releases
// a lock it may hold, and the run reports the operation's own outcome.
TEST(Ruvia, db_migrator_postgresql_run_ends_on_cancellation_and_timeout) {
    using peer_type = ruvia::test::backend_startup_peer;
    for (const bool cancel : {true, false}) {
        SCOPED_TRACE(cancel ? "cancelled" : "timed out");
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>({std::vector<peer_type::postgres_reply>({{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}, .hold_ = 1}})}));
        ruvia::stop_source stop;
        const auto lock_requested = [&] {
            for (const auto& parse : peer.postgres_parses()) {
                if (parse.sql_.find("pg_advisory_lock") != std::string::npos) {
                    return true;
                }
            }
            return false;
        };
        const auto started = std::chrono::steady_clock::now();
        const auto code = cancel ? interrupted_migration(scripted_config(peer, ruvia::db_driver::postgresql), {.stop_token_ = stop.token()}, &stop, lock_requested) : interrupted_migration(scripted_config(peer, ruvia::db_driver::postgresql), {.timeout_ = std::chrono::milliseconds(200)}, nullptr, lock_requested);
        EXPECT_TRUE(code == (cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout));
        EXPECT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
        // Answering the held lock only reaches a connection the run closed.
        peer.release_hold(1);
        peer.wait_for_disconnects();
    }
}

TEST(Ruvia, db_migrator_rejects_a_stopped_token_and_non_positive_timeout_before_connecting) {
    using peer_type = ruvia::test::backend_startup_peer;
    peer_type peer;
    const auto config = scripted_config(peer, ruvia::db_driver::postgresql);
    ruvia::stop_source stop;
    stop.request_stop();
    std::optional<std::error_code> code;
    try {
        ruvia::db_migrator::run(config, {}, {}, {.stop_token_ = stop.token()});
    } catch (const ruvia::db_error& error) {
        code = error.code();
    }
    EXPECT_TRUE(code == ruvia::backend_error_code::cancelled);
    for (const auto invalid : {std::chrono::milliseconds(0), std::chrono::milliseconds(-1)}) {
        EXPECT_THROW(ruvia::db_migrator::run(config, {}, {}, {.timeout_ = invalid}), std::invalid_argument);
    }
    EXPECT_EQ(peer.startups(), std::size_t{0});
}

TEST(Ruvia, db_migrator_requires_a_valid_loop_and_runs_only_on_it) {
    EXPECT_THROW((void)ruvia::db_migrator(ruvia::event_loop_ref{}, ruvia::db_config{.driver_ = ruvia::db_driver::postgresql}), std::invalid_argument);
    ruvia::worker_pool without_lookups({.loop_count_ = 2, .blocking_pool_ = static_cast<ruvia::blocking_pool*>(nullptr)});
    EXPECT_THROW((void)ruvia::db_migrator(without_lookups.loop(0), ruvia::db_config{.driver_ = ruvia::db_driver::postgresql, .host_ = "db.example"}), std::invalid_argument);
    const ruvia::db_migrator migrator(without_lookups.loop(0), ruvia::db_config{.driver_ = ruvia::db_driver::postgresql, .host_ = "127.0.0.1", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}});
    auto migration = migrator.migrate({});
    without_lookups.start();
    auto run = without_lookups.loop(1).submit(std::move(migration)).take_value();
    run.wait();
    without_lookups.join();
    EXPECT_THROW((void)std::move(run).take_value(), std::logic_error);
}

TEST(Ruvia, db_migrator_rejects_out_of_order_history_before_executing_earlier_pending_ddl) {
    using peer_type = ruvia::test::backend_startup_peer;
    const std::array migrations{
        ruvia::db_migration({.id_ = "001", .sql_ = "CREATE TABLE t1(id INT)", .atomicity_ = ruvia::db_migration_atomicity::unwrapped}),
        ruvia::db_migration({.id_ = "002", .sql_ = "CREATE TABLE t2(id INT)", .atomicity_ = ruvia::db_migration_atomicity::unwrapped}),
    };
    // "001" is absent, while "002" is already recorded: must reject before running "001" DDL.
    peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>({std::vector<peer_type::postgres_reply>({
        {.column_ = "", .command_ = "SET"},
        {.column_ = "pg_advisory_lock", .rows_ = {""}},
        {.column_ = "", .command_ = "RESET"},
        {.column_ = "", .command_ = "CREATE TABLE"},
        {.column_ = "?column?", .type_ = 23, .rows_ = {"1"}},
        {.column_ = "checksum"},
        {.column_ = "checksum", .rows_ = {"any-recorded-digest"}},
        {.column_ = "pg_advisory_unlock", .type_ = 16, .rows_ = {"t"}},
    })}));
    EXPECT_THROW((void)ruvia::db_migrator::run(scripted_config(peer, ruvia::db_driver::postgresql), migrations), std::runtime_error);
    for (const auto& parse : peer.postgres_parses()) {
        EXPECT_EQ(parse.sql_.find("CREATE TABLE t1"), std::string::npos);
    }
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_migrator_rejects_unverifiable_mariadb_history) {
    using peer_type = ruvia::test::backend_startup_peer;
    const std::array migrations{ruvia::db_migration({.id_ = "001", .sql_ = "CREATE TABLE t(id INT)"})};
    for (const bool null : {false, true}) {
        peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = std::string("")}, {.rows_ = std::vector<std::string>({std::string("1")})}, {.column_ = std::string("")}, {.rows_ = std::vector<std::string>({std::string("1")})}, {.column_ = std::string("checksum"), .rows_ = std::vector<std::string>({std::string("")}), .null_rows_ = std::vector<bool>(1, null)}, {.column_ = std::string(""), .affected_rows_ = 1}, {.column_ = std::string("")}}), peer_type::after_startup::idle);
        check_unverifiable_history(peer, ruvia::db_driver::mariadb, migrations);
    }
}

TEST(Ruvia, db_migrator_rejects_mariadb_history_without_a_digest_column) {
    using peer_type = ruvia::test::backend_startup_peer;
    peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = std::string("")}, {.rows_ = std::vector<std::string>({std::string("1")})}, {.column_ = std::string("")}, {}, {.column_ = std::string("")}, {.column_ = std::string("")}}), peer_type::after_startup::idle);
    check_unverifiable_history(peer, ruvia::db_driver::mariadb, {});
}

TEST(Ruvia, db_migrator_applies_and_records_mariadb_migrations_on_the_callers_loop) {
    using peer_type = ruvia::test::backend_startup_peer;
    const std::array migrations{ruvia::db_migration({.id_ = "001", .sql_ = "CREATE TABLE IF NOT EXISTS t(id INT)"})};
    peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = ""}, {.rows_ = {"1"}}, {.column_ = ""}, {.rows_ = {"1"}}, {.column_ = "checksum"}, {.column_ = "count", .rows_ = {"0"}}, {.column_ = ""}, {.column_ = "", .affected_rows_ = 1}, {.column_ = ""}}), peer_type::after_startup::idle);
    const auto report = ruvia::db_migrator::run(scripted_config(peer, ruvia::db_driver::mariadb), migrations);
    ASSERT_EQ(report.applied().size(), std::size_t{1});
    EXPECT_EQ(report.applied()[0], "001");
    EXPECT_TRUE(report.skipped().empty());
}

TEST(Ruvia, db_migrator_mariadb_run_ends_on_cancellation_and_timeout) {
    using peer_type = ruvia::test::backend_startup_peer;
    for (const bool cancel : {true, false}) {
        SCOPED_TRACE(cancel ? "cancelled" : "timed out");
        peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = ""}, {.rows_ = {"1"}, .hold_ = 1}}), peer_type::after_startup::idle);
        ruvia::stop_source stop;
        const auto lock_requested = [&] {
            for (const auto& command : peer.maria_commands()) {
                if (command.find("GET_LOCK") != std::string::npos) {
                    return true;
                }
            }
            return false;
        };
        const auto started = std::chrono::steady_clock::now();
        const auto code = cancel ? interrupted_migration(scripted_config(peer, ruvia::db_driver::mariadb), {.stop_token_ = stop.token()}, &stop, lock_requested) : interrupted_migration(scripted_config(peer, ruvia::db_driver::mariadb), {.timeout_ = std::chrono::milliseconds(200)}, nullptr, lock_requested);
        EXPECT_TRUE(code == (cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout));
        EXPECT_TRUE(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
        // Answering the held lock only reaches a connection the run closed.
        peer.release_hold(1);
        peer.wait_for_disconnects();
    }
}

// When an exclusive waiter (in_transaction) times out while waiting behind
// an in-flight shared statement, unlinking happens immediately on timer
// resolution so queued shared statements join the active connection without
// waiting for the timed-out coroutine's deferred resumption.
TEST(Ruvia, db_pool_exclusive_waiter_timeout_immediately_unblocks_queued_shared_statements) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(
        std::vector<peer_type::maria_reply>({
            {.rows_ = {"first"}, .hold_ = 1},
            {.rows_ = {"second"}, .batch_ = 2},
            {.rows_ = {"third"}},
        }),
        peer_type::after_startup::idle);
    auto cfg = peer.config();
    cfg.driver_ = db_driver::mariadb;
    cfg.pool_size_per_worker_ = 1;
    pipeline_test::outcome q1;
    pipeline_test::outcome tx_outcome;
    pipeline_test::outcome q2;
    pipeline_test::outcome q3;
    const auto run_timed_out_tx = [](db_client& connected, pipeline_test::outcome& out) -> task<void> {
        const auto rollback_only_tx = [](db_transaction& tx) -> task<void> {
            co_await tx.rollback();
        };
        try {
            co_await connected.executor().with_options({.timeout_ = std::chrono::milliseconds(80)}).in_transaction(rollback_only_tx);
        } catch (const db_error& error) {
            pipeline_test::record_failure(error, out);
        }
    };
    test::run_db_client(cfg, {.queue_capacity_ = 16}, [&](db_client& connected) -> task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        task_group scope(connected.worker());
        scope.spawn(pipeline_test::query(executor, "SELECT v FROM first_q", q1));
        scope.spawn(run_timed_out_tx(connected, tx_outcome));
        scope.spawn(pipeline_test::query(executor, "SELECT v FROM second_q", q2));
        scope.spawn(pipeline_test::query(executor, "SELECT v FROM third_q", q3));
        (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(160));
        peer.release_hold(1);
        co_await scope.join();
    });
    EXPECT_EQ(tx_outcome.error_, backend_error_code::timeout);
    EXPECT_EQ(q1.value_, "first");
    EXPECT_EQ(q2.value_, "second");
    EXPECT_EQ(q3.value_, "third");
    EXPECT_EQ(peer.startups(), std::size_t{1});
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_stream_read_honors_host_stop_while_per_call_token_stays_live) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<peer_type::postgres_reply>({{.rows_ = {"first", "second"}, .command_ = "SELECT 2", .deferred_ = true, .first_row_before_hold_ = true}}));
    auto config = peer.config();
    config.read_timeout_.reset();
    stop_source per_call_stop;
    std::optional<std::error_code> failure;
    test::run_db_client(config, {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
        auto stream = co_await connected.executor().query_stream("SELECT v");
        const auto first = co_await stream.read({.stop_token_ = per_call_stop.token()});
        EXPECT_TRUE(first && first->at("v").as<std::string_view>() == "first");
        task_group pending(connected.worker());
        const auto stop_host = [&]() -> task<void> {
            (void)co_await sleep_for(connected.worker(), std::chrono::milliseconds(20));
            connected.request_stop();
        };
        pending.spawn(stop_host());
        try {
            (void)co_await stream.read({.stop_token_ = per_call_stop.token()});
        } catch (const db_error& error) {
            failure = error.code();
        }
        co_await pending.join();
    });
    EXPECT_FALSE(per_call_stop.stop_requested());
    EXPECT_TRUE(failure == backend_error_code::closing || failure == backend_error_code::cancelled);
    peer.release_replies();
    peer.wait_for_disconnects();
}
#endif

TEST(Ruvia, context_rejects_unconfigured_database_client) {
    const auto response = ruvia::test::with_context(ruvia::test_request::get("/capabilities"), [&](ruvia::context& context_value) -> ruvia::task<void> {
        bool database_rejected = false;
        try {
            static_cast<void>(ruvia::db(context_value));
        } catch (const ruvia::db_error& error) {
            database_rejected = error.code() == ruvia::backend_error_code::not_configured;
        }
        EXPECT_TRUE(database_rejected);
        co_return;
    });
    (void)response;
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_stream_result_multi_row_read_preserves_row_storage_identity) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    const std::string row0(96, 'a');
    const std::string row1(128, 'b');
    const std::string row2(160, 'c');
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        std::vector<peer_type::postgres_reply>({
            {.column_ = "payload", .rows_ = {row0, row1, row2}, .command_ = "SELECT 3"},
        }));
    test::run_db_client(peer.config(), {}, [&](db_client& connected) -> task<void> {
        auto stream = co_await connected.executor().query_stream("SELECT payload FROM items");
        const auto first = co_await stream.read();
        EXPECT_TRUE(first.has_value());
        if (first) {
            EXPECT_EQ(first->at("payload").as<std::string_view>(), std::optional<std::string_view>(row0));
        }

        // Moving db_stream_result between reads keeps state_ and row_storage_ address-stable.
        auto moved_stream = std::move(stream);
        const auto second = co_await moved_stream.read();
        EXPECT_TRUE(second.has_value());
        if (second) {
            EXPECT_EQ(second->at("payload").as<std::string_view>(), std::optional<std::string_view>(row1));
        }

        const auto third = co_await moved_stream.read();
        EXPECT_TRUE(third.has_value());
        if (third) {
            EXPECT_EQ(third->at("payload").as<std::string_view>(), std::optional<std::string_view>(row2));
        }

        EXPECT_FALSE((co_await moved_stream.read()).has_value());
        EXPECT_FALSE(moved_stream.active());
    });
}

TEST(Ruvia, db_in_transaction_expired_deadline_throws_timeout_not_invalid_argument) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {});
    test::run_db_client(peer.config(), {}, [&](db_client& connected) -> task<void> {
        const auto expired_deadline = operation_timeout(std::chrono::steady_clock::now() - std::chrono::milliseconds(1));
        try {
            co_await connected.executor().with_options({.timeout_ = expired_deadline}).in_transaction([](db_transaction&) -> task<void> {
                co_return;
            });
            ADD_FAILURE() << "expected timeout for already-expired transaction deadline";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::timeout);
        }
    });
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_mariadb_rejects_extreme_utc_microseconds_without_year_wraparound) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    static_assert(!noexcept(std::declval<const db_field&>().try_as<std::int64_t>()));
    static_assert(!noexcept(std::declval<const db_field&>().try_as<civil_date>()));

    const utc_microseconds wrapped_future = std::chrono::sys_days{std::chrono::year{2024} / std::chrono::January / std::chrono::day{1}} + std::chrono::days{65536 * 365};
    const utc_microseconds wrapped_past = std::chrono::sys_days{std::chrono::year{2024} / std::chrono::January / std::chrono::day{1}} - std::chrono::days{65536 * 365};

    peer_type peer(std::vector<peer_type::maria_reply>({{.rows_ = {"ok"}}}), peer_type::after_startup::reaccept);
    test::run_db_client(scripted_config(peer, db_driver::mariadb), {}, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        for (const auto extreme : {wrapped_future, wrapped_past}) {
            EXPECT_THROW((void)co_await db.query("SELECT ? AS v", extreme), std::out_of_range);
        }
        const auto ok = co_await db.query("SELECT 'ok' AS v");
        EXPECT_EQ(ok.size(), std::size_t{1});
    });
}
#endif

namespace db_public_contract_test {

template <typename client_type>
concept can_bind_db_temp_alias = requires(const client_type& c) {
    ruvia::bind_db(std::string("tmp"), c);
};

template <typename client_type>
concept can_bind_db_rvalue_client = requires(client_type&& c) {
    ruvia::bind_db("tmp", std::move(c));
};

template <typename host_type>
concept has_legacy_free_use_db = requires(host_type& h, const ruvia::db_config& cfg) {
    ruvia::use_db(h, cfg);
};

template <typename host_type, typename client_type>
concept has_legacy_free_bind_db = requires(host_type& h, const client_type& c) {
    ruvia::bind_db(h, "default", c);
};

template <typename exec_type>
concept has_notify_method = requires(const exec_type& e) {
    e.notify("ch", "payload");
};

template <typename tx_type>
concept has_pg_tx_methods =
    requires(tx_type& tx) { tx.advisory_lock(std::int64_t{1}); } ||
    requires(tx_type& tx) { tx.try_advisory_lock(std::int64_t{1}); } ||
    requires(tx_type& tx) { tx.declare_cursor("cur", "SELECT 1"); } ||
    requires(tx_type& tx) { tx.fetch_cursor("cur"); } ||
    requires(tx_type& tx) { tx.close_cursor("cur"); } ||
    requires(tx_type& tx) { tx.notify("ch"); };

template <typename row_type>
concept has_string_subscript = requires(const row_type& r) {
    r[std::string_view("col")];
};

template <typename row_type>
concept has_try_at = requires(const row_type& r) {
    r.try_at(std::string_view("col"));
};

static_assert(!can_bind_db_temp_alias<ruvia::db_client>);
static_assert(!can_bind_db_rvalue_client<ruvia::db_client>);
static_assert(!has_legacy_free_use_db<ruvia::test_app>);
static_assert(!has_legacy_free_bind_db<ruvia::router, ruvia::db_client>);
static_assert(!has_notify_method<ruvia::db_executor>);
static_assert(!has_pg_tx_methods<ruvia::db_transaction>);
#ifdef RUVIA_ENABLE_POSTGRESQL
static_assert(has_notify_method<ruvia::pg_executor>);
static_assert(has_pg_tx_methods<ruvia::pg_transaction>);
static_assert(!std::is_constructible_v<ruvia::pg_transaction, ruvia::db_transaction&&>);
#endif
static_assert(!has_string_subscript<ruvia::db_row>);
static_assert(!has_try_at<ruvia::db_row>);

class contract_db_install_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/contract-db-install")
    RUVIA_ROUTES_BEGIN(contract_db_install_controller)
    RUVIA_GET("/default", check_default);
    RUVIA_GET("/borrowed", query_borrowed);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> check_default(ruvia::context& c) {
        try {
            (void)ruvia::db(c);
            co_return c.text("configured");
        } catch (const ruvia::db_error& err) {
            if (err.code() == ruvia::backend_error_code::not_configured) {
                co_return c.text("not_configured");
            }
            throw;
        }
    }

    ruvia::task<ruvia::http_response> query_borrowed(ruvia::context& c) {
        const auto rows = co_await ruvia::db(c, "borrowed").query("SELECT 'bound-ok' AS v");
        co_return c.text(rows.front().at("v").as<std::string_view>().value_or(""));
    }
};

}  // namespace db_public_contract_test

TEST(Ruvia, db_host_install_clear_bind_and_owned_value_contracts) {
    using namespace ruvia;

    // db_value::owned takes ownership of right-hand string/bytes buffers.
    const auto owned_str = [] {
        std::string transient(64, 'z');
        return db_value::owned(std::move(transient));
    }();
    EXPECT_EQ(owned_str.type(), db_value_type::string);
    EXPECT_EQ(owned_str.text(), std::string(64, 'z'));

    const auto owned_bin = [] {
        model_bytes transient(std::vector<std::byte>{std::byte{0xde}, std::byte{0xad}, std::byte{0xbe}, std::byte{0xef}});
        return db_value::owned(std::move(transient));
    }();
    EXPECT_EQ(owned_bin.type(), db_value_type::bytes);
    EXPECT_EQ(owned_bin.bytes().size(), std::size_t{4});

    // host.install(use_db(cfg)) followed by host.install(clear_db()) clears DB registrations.
    {
        test_app app;
        db_config cfg{.driver_ = database_drivers.front(), .host_ = "127.0.0.1", .tls_ = {.mode_ = client_tls_mode::disabled}};
        app.install(use_db(cfg))
            .install(clear_db())
            .controllers<db_public_contract_test::contract_db_install_controller>();
        const auto resp = app.dispatch(test_request::get("/contract-db-install/default"));
        EXPECT_EQ(resp.status(), http_status::ok);
        EXPECT_EQ(resp.body(), "not_configured");
    }

    // host.install(bind_db(alias, client)) lends a connected standalone db_client to test_app.
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "v", .rows_ = {"bound-ok"}}});
    auto cfg = peer.config();
#else
    peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = "v", .rows_ = {"bound-ok"}}}), peer_type::after_startup::idle);
    auto cfg = peer.config();
    cfg.driver_ = db_driver::mariadb;
    cfg.username_ = "test";
#endif
    worker_pool pool({.loop_count_ = 1});
    auto loop = pool.loop(0);
    db_client client(loop, cfg);
    pool.start();
    loop.submit(client.connect()).take_value().take_value();
    {
        test_app app(loop);
        app.install(bind_db("borrowed", client))
            .controllers<db_public_contract_test::contract_db_install_controller>();
        const auto resp = app.dispatch(test_request::get("/contract-db-install/borrowed"));
        EXPECT_EQ(resp.status(), http_status::ok);
        EXPECT_EQ(resp.body(), "bound-ok");
    }
    loop.submit(client.shutdown()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, db_pool_close_slot_wakes_unbounded_tls_preparation_waiter) {
    using namespace ruvia;
    blocking_pool blocking({.thread_count_ = 1, .queue_capacity_ = 4});
    worker_pool pool({.loop_count_ = 1, .blocking_pool_ = &blocking});
    pool.start();
    auto loop = pool.loop(0);

    std::binary_semaphore blocker_entered(0);
    std::binary_semaphore release_blocker(0);
    const auto run_hold = [&]() -> task<void> {
        (void)co_await run_blocking(loop.worker(), [&] {
            blocker_entered.release();
            release_blocker.acquire();
        });
    };
    auto hold = loop.submit(run_hold()).take_value();
    ASSERT_TRUE(blocker_entered.try_acquire_for(std::chrono::seconds(5)));

    // Two slots share TLS preparation with unbounded connect_timeout_: slot 0
    // waits on the held blocking pool while slot 1 enters unbounded sleep().
    // Cancelling connect() must wake slot 1 via close_slot() without hanging.
    db_config config{
        .driver_ = database_drivers.front(),
        .host_ = "127.0.0.1",
        .port_ = 1,
        .tls_ = {.ca_file_ = "absent-unbounded-tls-ca.pem"},
        .pool_size_per_worker_ = 2,
        .connect_timeout_ = std::nullopt,
    };
    db_client client(loop, config);
    stop_source stop;
    const auto run_connect = [&]() -> task<void> {
        try {
            co_await client.connect({.stop_token_ = stop.token()});
            ADD_FAILURE() << "expected cancelled connect";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::cancelled);
        }
    };
    auto connecting = loop.submit(run_connect()).take_value();

    // Let both connect workers reach ensure_tls_prepared() (slot 0 on blocking
    // pool, slot 1 parked in unbounded sleep()), then cancel so close_slot(1)
    // clears tls_waiting_ before the blocking pool finishes slot 0.
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    stop.request_stop();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    release_blocker.release();
    const bool finished = connecting.wait_for(std::chrono::seconds(5));
    EXPECT_TRUE(finished);
    std::move(connecting).take_value();
    std::move(hold).take_value();
    loop.submit(client.shutdown()).take_value().take_value();
    pool.join();
}

TEST(Ruvia, db_registry_multi_alias_connect_rolls_back_on_partial_failure_and_bounds_concurrency) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;

    for (const auto driver : database_drivers) {
        const auto proto = driver == db_driver::postgresql ? peer_type::protocol::postgresql : peer_type::protocol::mariadb;

        // Full startup with >4 aliases exercises the bounded concurrent alias worker loop.
        {
            peer_type peer0(proto, false, peer_type::after_startup::idle);
            peer_type peer1(proto, false, peer_type::after_startup::idle);
            peer_type peer2(proto, false, peer_type::after_startup::idle);
            peer_type peer3(proto, false, peer_type::after_startup::idle);
            peer_type peer4(proto, false, peer_type::after_startup::idle);
            test_app app;
            app.install(use_db(db_registration_config{.alias_ = "default", .config_ = peer0.config(driver)}))
                .install(use_db(db_registration_config{.alias_ = "a1", .config_ = peer1.config(driver)}))
                .install(use_db(db_registration_config{.alias_ = "a2", .config_ = peer2.config(driver)}))
                .install(use_db(db_registration_config{.alias_ = "a3", .config_ = peer3.config(driver)}))
                .install(use_db(db_registration_config{.alias_ = "a4", .config_ = peer4.config(driver)}))
                .controllers<db_public_contract_test::contract_db_install_controller>();
            const auto resp = app.dispatch(test_request::get("/contract-db-install/default"));
            EXPECT_EQ(resp.status(), http_status::ok);
            EXPECT_EQ(resp.body(), "configured");
            EXPECT_EQ(peer0.startups(), std::size_t{1});
            EXPECT_EQ(peer1.startups(), std::size_t{1});
            EXPECT_EQ(peer2.startups(), std::size_t{1});
            EXPECT_EQ(peer3.startups(), std::size_t{1});
            EXPECT_EQ(peer4.startups(), std::size_t{1});
        }

        // Partial failure must cancel slow sibling connects promptly and disconnect already-connected aliases.
        {
            peer_type ok1(proto, false, peer_type::after_startup::idle);
            peer_type ok2(proto, false, peer_type::after_startup::idle);
            peer_type failing(proto, true, peer_type::after_startup::idle);
            peer_type slow1(proto, true, peer_type::after_startup::idle);
            peer_type slow2(proto, true, peer_type::after_startup::idle);

            auto ok1_cfg = ok1.config(driver);
            ok1_cfg.connect_timeout_ = std::chrono::seconds(5);
            auto ok2_cfg = ok2.config(driver);
            ok2_cfg.connect_timeout_ = std::chrono::seconds(5);
            auto failing_cfg = failing.config(driver);
            failing_cfg.connect_timeout_ = std::chrono::milliseconds(150);
            auto slow1_cfg = slow1.config(driver);
            slow1_cfg.connect_timeout_ = std::chrono::seconds(10);
            auto slow2_cfg = slow2.config(driver);
            slow2_cfg.connect_timeout_ = std::chrono::seconds(10);

            test_app app;
            app.install(use_db(db_registration_config{.alias_ = "ok1", .config_ = ok1_cfg}))
                .install(use_db(db_registration_config{.alias_ = "ok2", .config_ = ok2_cfg}))
                .install(use_db(db_registration_config{.alias_ = "failing", .config_ = failing_cfg}))
                .install(use_db(db_registration_config{.alias_ = "slow1", .config_ = slow1_cfg}))
                .install(use_db(db_registration_config{.alias_ = "slow2", .config_ = slow2_cfg}))
                .controllers<db_public_contract_test::contract_db_install_controller>();

            const auto started = std::chrono::steady_clock::now();
            bool timed_out = false;
            try {
                (void)app.dispatch(test_request::get("/contract-db-install/default"));
                ADD_FAILURE() << "expected multi-alias startup timeout";
            } catch (const db_error& error) {
                timed_out = error.code() == backend_error_code::timeout;
            }
            const auto elapsed = std::chrono::steady_clock::now() - started;
            EXPECT_TRUE(timed_out);
            EXPECT_LT(elapsed, std::chrono::seconds(5));
            ok1.wait_for_disconnects();
            ok2.wait_for_disconnects();
            EXPECT_EQ(ok1.startups(), std::size_t{1});
            EXPECT_EQ(ok2.startups(), std::size_t{1});
        }
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace {

class pg_pre_sync_ddl_peer final {
public:
    explicit pg_pre_sync_ddl_peer(bool in_transaction) :
        in_transaction_(in_transaction),
        acceptor_(io_) {
        const asio::ip::tcp::endpoint endpoint(asio::ip::make_address("127.0.0.1"), 0);
        acceptor_.open(endpoint.protocol());
        acceptor_.set_option(asio::socket_base::reuse_address(true));
        acceptor_.set_option(asio::socket_base::receive_buffer_size(4096));
        acceptor_.bind(endpoint);
        acceptor_.listen();
        port_ = acceptor_.local_endpoint().port();
        worker_ = std::thread([this] {
            run();
        });
    }

    ~pg_pre_sync_ddl_peer() noexcept {
        stop();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

    pg_pre_sync_ddl_peer(const pg_pre_sync_ddl_peer&) = delete;
    pg_pre_sync_ddl_peer& operator=(const pg_pre_sync_ddl_peer&) = delete;

    [[nodiscard]] ruvia::db_config config() const {
        return ruvia::db_config{
            .driver_ = ruvia::db_driver::postgresql,
            .host_ = "127.0.0.1",
            .port_ = port_,
            .username_ = "test",
            .password_ = "test",
            .tls_ = {.mode_ = ruvia::client_tls_mode::disabled},
            .database_ = "test",
            .pool_size_per_worker_ = 2,
            .statement_policy_ = ruvia::db_statement_policy::cached,
        };
    }

    void stop() noexcept {
        if (!stopping_.exchange(true, std::memory_order_acq_rel)) {
            std::error_code ignored;
            acceptor_.close(ignored);
            stall_gate_.release();
        }
    }

    [[nodiscard]] bool saw_ddl_parse() const noexcept {
        return saw_ddl_parse_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool saw_commit_parse() const noexcept {
        return saw_commit_parse_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool saw_sync_on_ddl_slot() const noexcept {
        return saw_sync_on_ddl_slot_.load(std::memory_order_acquire);
    }
    [[nodiscard]] bool third_query_described_statement() const noexcept {
        return third_query_described_statement_.load(std::memory_order_acquire);
    }

private:
    static std::uint32_t read_be32(const unsigned char* data) noexcept {
        return (std::uint32_t{data[0]} << 24) | (std::uint32_t{data[1]} << 16) | (std::uint32_t{data[2]} << 8) | std::uint32_t{data[3]};
    }

    static void append_be16(std::string& out, std::uint16_t value) {
        out.push_back(static_cast<char>(value >> 8));
        out.push_back(static_cast<char>(value & 0xffU));
    }

    static void append_be32(std::string& out, std::uint32_t value) {
        out.push_back(static_cast<char>((value >> 24) & 0xffU));
        out.push_back(static_cast<char>((value >> 16) & 0xffU));
        out.push_back(static_cast<char>((value >> 8) & 0xffU));
        out.push_back(static_cast<char>(value & 0xffU));
    }

    static void append_msg(std::string& out, char type, std::string_view payload) {
        out.push_back(type);
        append_be32(out, static_cast<std::uint32_t>(payload.size() + 4U));
        out.append(payload);
    }

    static void append_row_desc(std::string& out, std::span<const std::string_view> columns) {
        std::string payload;
        append_be16(payload, static_cast<std::uint16_t>(columns.size()));
        for (const auto col : columns) {
            payload.append(col);
            payload.push_back('\0');
            append_be32(payload, 0);
            append_be16(payload, 0);
            append_be32(payload, 25);  // TEXT OID
            append_be16(payload, 0xffffU);
            append_be32(payload, 0xffffffffU);
            append_be16(payload, 0);
        }
        append_msg(out, 'T', payload);
    }

    static void append_data_row(std::string& out, std::span<const std::string_view> values) {
        std::string payload;
        append_be16(payload, static_cast<std::uint16_t>(values.size()));
        for (const auto val : values) {
            append_be32(payload, static_cast<std::uint32_t>(val.size()));
            payload.append(val);
        }
        append_msg(out, 'D', payload);
    }

    static bool do_startup(asio::ip::tcp::socket& sock) {
        std::error_code ec;
        for (;;) {
            std::array<unsigned char, 4> len_buf{};
            asio::read(sock, asio::buffer(len_buf), ec);
            if (ec) {
                return false;
            }
            const auto len = read_be32(len_buf.data());
            if (len < 8 || len > 65536) {
                return false;
            }
            std::vector<unsigned char> body(len - 4U);
            asio::read(sock, asio::buffer(body), ec);
            if (ec) {
                return false;
            }
            const auto code = read_be32(body.data());
            if (code == 80877103U || code == 80877104U) {
                const char no = 'N';
                asio::write(sock, asio::buffer(&no, 1), ec);
                if (ec) {
                    return false;
                }
                continue;
            }
            break;
        }
        std::string out;
        append_msg(out, 'R', std::string(4, '\0'));
        for (const auto& [k, v] : std::array{std::pair{"server_version", "16.6"}, std::pair{"server_encoding", "UTF8"}, std::pair{"client_encoding", "UTF8"}, std::pair{"DateStyle", "ISO, MDY"}, std::pair{"integer_datetimes", "on"}, std::pair{"standard_conforming_strings", "on"}, std::pair{"TimeZone", "UTC"}}) {
            std::string param(k);
            param.push_back('\0');
            param.append(v);
            param.push_back('\0');
            append_msg(out, 'S', param);
        }
        std::string key;
        append_be32(key, 1);
        append_be32(key, 2);
        append_msg(out, 'K', key);
        append_msg(out, 'Z', "I");
        asio::write(sock, asio::buffer(out), ec);
        return !ec;
    }

    struct pg_message final {
        char type_{'\0'};
        std::string body_{};
    };

    static std::optional<pg_message> read_message(asio::ip::tcp::socket& sock) {
        std::error_code ec;
        std::array<unsigned char, 5> hdr{};
        asio::read(sock, asio::buffer(hdr), ec);
        if (ec) {
            return std::nullopt;
        }
        const auto len = read_be32(hdr.data() + 1);
        if (len < 4) {
            return std::nullopt;
        }
        pg_message msg{.type_ = static_cast<char>(hdr[0])};
        msg.body_.resize(len - 4U);
        if (!msg.body_.empty()) {
            asio::read(sock, asio::buffer(msg.body_), ec);
            if (ec) {
                return std::nullopt;
            }
        }
        return msg;
    }

    static std::string_view parse_sql(const pg_message& msg) noexcept {
        const auto name_end = msg.body_.find('\0');
        if (name_end == std::string::npos || name_end + 1U >= msg.body_.size()) {
            return {};
        }
        const auto sql_end = msg.body_.find('\0', name_end + 1U);
        if (sql_end == std::string::npos) {
            return {};
        }
        return std::string_view(msg.body_).substr(name_end + 1U, sql_end - (name_end + 1U));
    }

    static bool serve_sync_flight(
        asio::ip::tcp::socket& sock,
        std::span<const std::string_view> columns,
        std::span<const std::string_view> row,
        std::string_view command_tag,
        char ready_status,
        bool* saw_describe_statement = nullptr,
        std::optional<pg_message> initial_msg = std::nullopt) {
        std::string out;
        for (;;) {
            const auto msg = initial_msg.has_value() ? std::exchange(initial_msg, std::nullopt) : read_message(sock);
            if (!msg || msg->type_ == 'X') {
                return false;
            }
            if (msg->type_ == 'C') {
                append_msg(out, '3', {});
            } else if (msg->type_ == 'P') {
                append_msg(out, '1', {});
            } else if (msg->type_ == 'B') {
                append_msg(out, '2', {});
            } else if (msg->type_ == 'D') {
                const bool is_statement = !msg->body_.empty() && msg->body_[0] == 'S';
                if (is_statement && saw_describe_statement != nullptr) {
                    *saw_describe_statement = true;
                }
                if (is_statement) {
                    std::string pdesc;
                    append_be16(pdesc, 1);
                    append_be32(pdesc, 20);  // INT8 OID
                    append_msg(out, 't', pdesc);
                }
                if (columns.empty()) {
                    append_msg(out, 'n', {});
                } else {
                    append_row_desc(out, columns);
                }
            } else if (msg->type_ == 'E') {
                if (!row.empty()) {
                    append_data_row(out, row);
                }
                std::string tag(command_tag);
                tag.push_back('\0');
                append_msg(out, 'C', tag);
            } else if (msg->type_ == 'S') {
                append_msg(out, 'Z', std::string_view(&ready_status, 1));
                std::error_code ec;
                asio::write(sock, asio::buffer(out), ec);
                return !ec;
            }
        }
    }

    void serve_cached_slot(asio::ip::tcp::socket& sock, pg_message first_msg) {
        const std::array<std::string_view, 1> cols1{"v"};
        const std::array<std::string_view, 1> row1{"v1"};
        const std::array<std::string_view, 1> row2{"v2"};
        const std::array<std::string_view, 2> cols2{"v", "extra"};
        const std::array<std::string_view, 2> row3{"v3", "added"};
        // 1st query (unnamed), 2nd query (cached named), BEGIN, ROLLBACK, 3rd query (post-DDL).
        if (!serve_sync_flight(sock, cols1, row1, "SELECT 1", 'I', nullptr, std::move(first_msg))) {
            return;
        }
        if (!serve_sync_flight(sock, cols1, row2, "SELECT 1", 'I')) {
            return;
        }
        if (!serve_sync_flight(sock, {}, {}, "BEGIN", 'T')) {
            return;
        }
        if (!serve_sync_flight(sock, {}, {}, "ROLLBACK", 'I')) {
            return;
        }
        bool described = false;
        if (!serve_sync_flight(sock, cols2, row3, "SELECT 1", 'I', &described)) {
            return;
        }
        third_query_described_statement_.store(described, std::memory_order_release);
        // Wait for clean client disconnect/Terminate instead of closing first.
        while (const auto trailing = read_message(sock)) {
            if (trailing->type_ == 'X') {
                break;
            }
        }
    }

    void serve_ddl_slot(asio::ip::tcp::socket& sock, pg_message first_msg) {
        std::optional<pg_message> pending(std::move(first_msg));
        if (in_transaction_ && !serve_sync_flight(sock, {}, {}, "BEGIN", 'T', nullptr, std::exchange(pending, std::nullopt))) {
            return;
        }
        // Read just the flushed DDL (and COMMIT when pooled), then stop reading
        // so the client's subsequent large commands stall in flush before Sync.
        std::size_t executes_seen = 0;
        const std::size_t target_executes = in_transaction_ ? 1U : 2U;
        while (executes_seen < target_executes) {
            const auto msg = pending.has_value() ? std::exchange(pending, std::nullopt) : read_message(sock);
            if (!msg || msg->type_ == 'X') {
                return;
            }
            if (msg->type_ == 'P') {
                const auto sql = parse_sql(*msg);
                if (sql.starts_with("ALTER TABLE")) {
                    saw_ddl_parse_.store(true, std::memory_order_release);
                } else if (sql == "COMMIT") {
                    saw_commit_parse_.store(true, std::memory_order_release);
                }
            } else if (msg->type_ == 'E') {
                ++executes_seen;
            } else if (msg->type_ == 'S') {
                saw_sync_on_ddl_slot_.store(true, std::memory_order_release);
                return;
            }
        }
        // Hold the socket open without draining so the client times out in flush.
        stall_gate_.acquire();
    }

    void serve_connection(asio::ip::tcp::socket sock) {
        if (!do_startup(sock)) {
            return;
        }
        auto first_msg = read_message(sock);
        if (!first_msg || first_msg->type_ == 'X') {
            return;
        }
        if (first_msg->type_ == 'P' && parse_sql(*first_msg).starts_with("SELECT v FROM items")) {
            serve_cached_slot(sock, std::move(*first_msg));
        } else {
            serve_ddl_slot(sock, std::move(*first_msg));
        }
    }

    void run() {
        std::vector<std::thread> sessions;
        for (std::size_t conn = 0; conn < 2U; ++conn) {
            asio::ip::tcp::socket sock(io_);
            std::error_code ec;
            acceptor_.accept(sock, ec);
            if (ec || stopping_.load(std::memory_order_acquire)) {
                break;
            }
            sessions.emplace_back([this, s = std::move(sock)]() mutable {
                serve_connection(std::move(s));
            });
        }
        for (auto& t : sessions) {
            if (t.joinable()) {
                t.join();
            }
        }
    }

    bool in_transaction_;
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    std::uint16_t port_{0};
    std::atomic<bool> stopping_{false};
    std::atomic<bool> saw_ddl_parse_{false};
    std::atomic<bool> saw_commit_parse_{false};
    std::atomic<bool> saw_sync_on_ddl_slot_{false};
    std::atomic<bool> third_query_described_statement_{false};
    std::binary_semaphore stall_gate_{0};
    std::thread worker_;
};

}  // namespace

TEST(Ruvia, db_postgresql_pipeline_flushed_ddl_timeout_before_sync_increments_ddl_epoch) {
    using namespace ruvia;
    constexpr std::string_view cached_sql = "SELECT v FROM items WHERE id = $1";
    const std::string big_payload(256U * 1024U, 'x');

    for (const bool in_tx : {false, true}) {
        SCOPED_TRACE(in_tx ? "explicit transaction pipeline" : "pooled pipeline with COMMIT");
        pg_pre_sync_ddl_peer peer(in_tx);
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            // Warm up a cached named prepared statement on slot 0.
            const auto first = co_await db.query(cached_sql, std::int64_t{1});
            EXPECT_EQ(first.front()[0].as<std::string_view>(), std::string_view("v1"));
            const auto second = co_await db.query(cached_sql, std::int64_t{1});
            EXPECT_EQ(second.front()[0].as<std::string_view>(), std::string_view("v2"));

            // Pin slot 0 in a transaction so the DDL pipeline runs on slot 1.
            co_await db.in_transaction([&](db_transaction& hold_tx) -> task<void> {
                const auto run_stalled_batch = [&](db_pipeline& batch) -> task<void> {
                    batch.execute("ALTER TABLE items ADD COLUMN extra TEXT");
                    if (!in_tx) {
                        batch.execute("COMMIT");
                    }
                    for (int i = 0; i < 16; ++i) {
                        batch.execute("SELECT $1", big_payload);
                    }
                    const operation_options short_timeout{
                        .timeout_ = operation_timeout(std::chrono::steady_clock::now() + std::chrono::milliseconds(150)),
                    };
                    try {
                        (void)co_await batch.flush(short_timeout);
                        ADD_FAILURE() << "expected pre-Sync flush timeout";
                    } catch (const db_error& error) {
                        EXPECT_EQ(error.code(), backend_error_code::timeout);
                    }
                };

                if (in_tx) {
                    co_await db.in_transaction([&](db_transaction& ddl_tx) -> task<void> {
                        auto batch = ddl_tx.pipeline();
                        co_await run_stalled_batch(batch);
                    });
                } else {
                    auto batch = db.pipeline();
                    co_await run_stalled_batch(batch);
                }
                co_await hold_tx.rollback();
            });

            // Slot 0 must re-describe its cached statement because the pool's
            // DDL epoch advanced after slot 1 flushed DDL before timing out.
            const auto after = co_await db.query(cached_sql, std::int64_t{1});
            EXPECT_EQ(after.column_names().size(), std::size_t{2});
            if (after.column_names().size() == 2U && !after.empty()) {
                EXPECT_EQ(after.front().at("v").as<std::string_view>(), std::string_view("v3"));
                EXPECT_EQ(after.front().at("extra").as<std::string_view>(), std::string_view("added"));
            }
        });
        peer.stop();

        EXPECT_TRUE(peer.saw_ddl_parse());
        if (!in_tx) {
            EXPECT_TRUE(peer.saw_commit_parse());
        }
        EXPECT_FALSE(peer.saw_sync_on_ddl_slot());
        EXPECT_TRUE(peer.third_query_described_statement());
    }
}
#endif
