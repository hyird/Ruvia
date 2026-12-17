#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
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
#include <gtest/gtest.h>

#include "db_pipeline_harness.h"
#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/db_executor.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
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
        auto cold = client.connect({.timeout_ = std::chrono::milliseconds(150)});
        loops.start();
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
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

#ifdef RUVIA_ENABLE_MARIADB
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
    test::run_db_client(peer.config(db_driver::mariadb), {}, [&](db_client& connected) -> task<void> {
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
