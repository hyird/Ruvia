#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <exception>
#include <future>
#include <initializer_list>
#include <memory>
#include <optional>
#include <semaphore>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <gtest/gtest.h>

#include "db/backend_peer_result.h"
#include "db/cache_test_support.h"
#include "db/handler_deadline.h"
#include "db_pipeline_harness.h"
#include "http_server_fixture.h"
#include "route_test_state.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/context.h"
#include "ruvia/db_client.h"
#include "ruvia/db_installer.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_listener.h"
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_installer.h"
#endif
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace {
using namespace ruvia;
using ruvia::test::database_drivers;

#ifdef RUVIA_ENABLE_POSTGRESQL
struct tx_signal final {
    bool set_{false};
    stop_source stop_;
    void notify() noexcept {
        set_ = true;
        stop_.request_stop();
    }
    task<void> wait(worker_ref w) const {
        while (!set_) {
            (void)co_await sleep_for(w, std::chrono::seconds(10), stop_.token());
        }
    }
};

task<void> hold_tx(db_executor exec, worker_ref w, tx_signal& entered, const tx_signal* rb, tx_signal* closed, stop_token idle_stop) {
    struct body final {
        worker_ref w_;
        tx_signal* entered_;
        const tx_signal* rb_;
        stop_token idle_stop_;
        task<void> operator()(db_transaction& tx) const {
            entered_->notify();
            if (rb_ != nullptr) {
                co_await rb_->wait(w_);
                co_await tx.rollback();
            } else {
                (void)co_await sleep_for(w_, std::chrono::seconds(10), idle_stop_);
            }
        }
    };
    try {
        co_await exec.in_transaction(body{w, &entered, rb, std::move(idle_stop)});
    } catch (const db_error&) {
        if (rb != nullptr) {
            throw;
        }
    }
    if (closed != nullptr) {
        closed->notify();
    }
}
#endif

[[nodiscard]] db_config retry_test_config(test::backend_startup_peer& peer) {
#ifdef RUVIA_ENABLE_POSTGRESQL
    return peer.config(db_driver::postgresql);
#else
    return peer.config(db_driver::mariadb);
#endif
}

}  // namespace

TEST(Ruvia, db_retry_classification_move_only_result_permanent_errors_and_cancellation) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    const auto cf = backend_error_code::command_failed;
    for (const auto& [err, exp] : std::array{
             std::pair{db_error(cf, db_driver::mariadb, "d", {.kind_ = db_error_kind::deadlock_detected, .vendor_code_ = 1213, .sqlstate_ = "40001"}), true},
             std::pair{db_error(cf, db_driver::mariadb, "l", {.kind_ = db_error_kind::deadlock_detected, .vendor_code_ = 1205, .sqlstate_ = "HY000"}), true},
             std::pair{db_error(cf, db_driver::mariadb, "s", {.kind_ = db_error_kind::serialization_failure, .sqlstate_ = "40001"}), true},
             std::pair{db_error(cf, db_driver::postgresql, "d", {.kind_ = db_error_kind::deadlock_detected, .sqlstate_ = "40P01"}), true},
             std::pair{db_error(cf, db_driver::postgresql, "s", {.kind_ = db_error_kind::serialization_failure, .sqlstate_ = "40001"}), true},
             std::pair{db_error(cf, db_driver::postgresql, "lt", {.kind_ = db_error_kind::lock_timeout, .sqlstate_ = "55P03"}), false},
             std::pair{db_error(cf, db_driver::mariadb, "u", {.kind_ = db_error_kind::unique_violation, .vendor_code_ = 1062, .sqlstate_ = "23000"}), false},
             std::pair{db_error(backend_error_code::io_error, db_driver::mariadb, "io", {.kind_ = db_error_kind::connection_lost, .vendor_code_ = 1213}), false},
             std::pair{db_error(backend_error_code::io_error, db_driver::postgresql, "io", {.kind_ = db_error_kind::serialization_failure, .sqlstate_ = "40001"}), false},
             std::pair{db_error(backend_error_code::timeout, db_driver::mariadb, "timeout", {.kind_ = db_error_kind::deadlock_detected, .vendor_code_ = 1213}), false},
             std::pair{db_error(backend_error_code::timeout, db_driver::mariadb, "to", {.kind_ = db_error_kind::statement_timeout}), false},
             std::pair{db_error(cf, std::nullopt, "unk", {.kind_ = db_error_kind::other, .vendor_code_ = 1213}), false},
         }) {
        EXPECT_EQ(is_retryable_db_error(err), exp);
    }

#ifdef RUVIA_ENABLE_POSTGRESQL
    const peer_type::postgres_reply beg{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, rb{.column_ = "", .command_ = "ROLLBACK"}, com{.column_ = "", .command_ = "COMMIT"};
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {beg, rb, beg, com, beg, rb, beg, rb, beg, rb, beg, rb});
#else
    const peer_type::maria_reply beg{.column_ = "", .status_ = 3}, end{.column_ = "", .status_ = 2};
    peer_type peer({beg, end, beg, end, beg, end, beg, end, beg, end, beg, end}, peer_type::after_startup::idle);
#endif
    const auto cfg = retry_test_config(peer);
    test::run_db_client(cfg, {}, [&](db_client& c) -> task<void> {
        int attempts = 0;
        auto pending = c.executor().in_transaction([&attempts, drv = cfg.driver_](db_transaction&) -> task<std::unique_ptr<int>> {
            if (++attempts == 1) {
                throw db_error(backend_error_code::command_failed, drv, "lock", {.kind_ = db_error_kind::deadlock_detected, .vendor_code_ = 1205});
            }
            co_return std::make_unique<int>(42);
        }, {.max_retries_ = 1, .retry_base_delay_ = 1ms, .retry_max_delay_ = 1ms});
        EXPECT_EQ(attempts, 0);
        const auto val = co_await std::move(pending);
        EXPECT_TRUE(attempts == 2 && val && *val == 42);

        for (const bool retryable : {true, false}) {
            int count = 0;
            try {
                co_await c.executor().in_transaction([&count, retryable, drv = cfg.driver_](db_transaction&) -> task<void> {
                    ++count;
                    throw db_error(backend_error_code::command_failed, drv, "fail", {.kind_ = retryable ? db_error_kind::deadlock_detected : db_error_kind::unique_violation, .vendor_code_ = retryable ? (count == 1 ? 1213 : 1205) : 1062});
                }, {.max_retries_ = 1, .retry_base_delay_ = 1ms, .retry_max_delay_ = 1ms});
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.vendor_code(), retryable ? 1205 : 1062);
            }
            EXPECT_EQ(count, retryable ? 2 : 1);
        }

        stop_source stop;
        int c_attempts = 0;
        const auto w = c.worker();
        for (int call = 0; call < 2; ++call) {
            try {
                co_await c.executor().with_options({.stop_token_ = stop.token()}).in_transaction([&c_attempts, w, &stop, drv = cfg.driver_](db_transaction&) -> task<void> {
                    if (++c_attempts == 1) {
                        EXPECT_EQ(w.post([&stop] {
                            stop.request_stop();
                        }).status(),
                            post_status::accepted);
                    }
                    throw db_error(backend_error_code::command_failed, drv, "d", {.kind_ = db_error_kind::deadlock_detected, .sqlstate_ = "40P01"});
                }, {.max_retries_ = 2, .retry_base_delay_ = 2s, .retry_max_delay_ = 2s});
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), backend_error_code::cancelled);
            }
            EXPECT_EQ(c_attempts, 1);
        }
    });
}

TEST(Ruvia, db_transaction_retries_startup_conflict_before_entering_callback) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    const auto check = [](peer_type& peer, db_driver driver) {
        test::run_db_client(peer.config(driver), {}, [](db_client& client) -> task<void> {
            int callbacks = 0;
            co_await client.executor().with_options({.timeout_ = 5s}).in_transaction([&callbacks](db_transaction&) -> task<void> {
                ++callbacks;
                co_return;
            }, {.max_retries_ = 1, .retry_base_delay_ = 1ms, .retry_max_delay_ = 1ms});
            EXPECT_EQ(callbacks, 1);
        });
        EXPECT_EQ(peer.startups(), 2U);
    };
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type pg(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
        {{.column_ = "", .error_ = "serialization failure", .sql_state_ = "40001"}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
    check(pg, db_driver::postgresql);
#endif
#ifdef RUVIA_ENABLE_MARIADB
    peer_type maria({{.column_ = "", .error_ = "deadlock", .code_ = 1213, .sql_state_ = "40001"}, {.column_ = "", .status_ = 3}, {.column_ = ""}}, peer_type::after_startup::reaccept);
    check(maria, db_driver::mariadb);
#endif
}

TEST(Ruvia, db_transaction_requires_active_server_state_before_callback) {
    using peer_type = test::backend_startup_peer;
    const auto check = [](peer_type& peer, db_driver driver) {
        test::run_db_client(peer.config(driver), {}, [](db_client& client) -> task<void> {
            const auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            try {
                co_await db.in_transaction([](db_transaction&) -> task<void> {
                    ADD_FAILURE() << "Transaction callback ran without a usable transaction";
                    co_return;
                });
                ADD_FAILURE() << "Expected inconsistent transaction status to be rejected";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::protocol_error);
                EXPECT_EQ(error.kind(), db_error_kind::protocol_mismatch);
            }
            const auto rows = co_await db.query("SELECT v FROM records");
            EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").as<std::string_view>() == "fresh");
        });
        EXPECT_EQ(peer.startups(), 2U);
    };
#ifdef RUVIA_ENABLE_POSTGRESQL
    for (const char status : {'I', 'E'}) {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.column_ = "", .command_ = "BEGIN", .status_ = status}, {.rows_ = {"fresh"}}});
        check(peer, db_driver::postgresql);
    }
#endif
#ifdef RUVIA_ENABLE_MARIADB
    peer_type maria({{.column_ = "", .status_ = 2}, {.rows_ = {"fresh"}}}, peer_type::after_startup::reaccept);
    check(maria, db_driver::mariadb);
#endif
}

TEST(Ruvia, db_rejected_rollback_discards_lease_without_resubmission) {
    using peer_type = test::backend_startup_peer;
    const auto check = [](peer_type& peer, db_driver driver) {
        test::run_db_client(peer.config(driver), {}, [](db_client& client) -> task<void> {
            const auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            try {
                co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                    co_await tx.rollback();
                });
                ADD_FAILURE() << "Expected ROLLBACK rejection";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::command_failed);
                EXPECT_EQ(error.sqlstate(), "42000");
            }
            const auto rows = co_await db.query("SELECT v FROM records");
            EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").as<std::string_view>() == "fresh");
        });
        EXPECT_EQ(peer.startups(), 2U);
    };
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type pg(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
        {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.status_ = 'E', .error_ = "rollback rejected", .sql_state_ = "42000"}, {.rows_ = {"fresh"}}});
    check(pg, db_driver::postgresql);
#endif
#ifdef RUVIA_ENABLE_MARIADB
    peer_type maria({{.column_ = "", .status_ = 3}, {.error_ = "rollback rejected", .code_ = 1064, .sql_state_ = "42000"}, {.rows_ = {"fresh"}}}, peer_type::after_startup::reaccept);
    check(maria, db_driver::mariadb);
#endif
}

TEST(Ruvia, db_idle_session_observes_client_shutdown_with_an_override_token) {
    using peer_type = test::backend_startup_peer;
    for (const auto driver : database_drivers) {
        const auto proto = driver == db_driver::postgresql ? peer_type::protocol::postgresql : peer_type::protocol::mariadb;
        peer_type peer(proto, false, peer_type::after_startup::idle, {}, 1);
        test::run_db_client(peer.config(driver), {}, [](db_client& client) -> task<void> {
            stop_source user;
            const auto db = client.executor().with_options({.stop_token_ = user.token()});
            try {
                co_await db.in_connection([&client](db_connection&) -> task<void> {
                    client.request_stop();
                    co_return;
                });
                ADD_FAILURE() << "Closed session reported success";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::closing);
            }
            EXPECT_FALSE(user.stop_requested());
        });
        peer.wait_for_disconnects();
    }
}

TEST(Ruvia, db_retry_observes_client_shutdown_with_an_override_token) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "ROLLBACK"}});
#else
    peer_type peer({{.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 2}}, peer_type::after_startup::idle);
#endif
    test::run_db_client(retry_test_config(peer), {}, [](db_client& client) -> task<void> {
        stop_source user;
        const auto db = client.executor().with_options({.stop_token_ = user.token()});
        try {
            co_await db.in_transaction([&client, &db](db_transaction& tx) -> task<void> {
                const auto driver = db.driver();
                co_await tx.rollback();
                client.request_stop();
#ifdef RUVIA_ENABLE_POSTGRESQL
                // The running callback keeps db alive, but cannot publish a new listener.
                EXPECT_THROW((void)pg_listen(db), std::logic_error);
#endif
                throw db_error(backend_error_code::command_failed, driver, "retry", {.kind_ = db_error_kind::serialization_failure});
            }, {.max_retries_ = 1, .retry_base_delay_ = 2ms, .retry_max_delay_ = 2ms});
            ADD_FAILURE() << "expected retry cancellation";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::cancelled);
        }
        EXPECT_FALSE(user.stop_requested());
    });
}

TEST(Ruvia, db_pool_config_startup_sizing_partial_failure_and_cancellation) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    EXPECT_FALSE(positive_size::try_from_value(0).has_value());
    EXPECT_THROW((void)positive_size(0), std::invalid_argument);

    for (const auto driver : database_drivers) {
        const auto proto = driver == db_driver::postgresql ? peer_type::protocol::postgresql : peer_type::protocol::mariadb;

        // 1. DNS host requires blocking pool; pool sizing & partial startup failure retire connected slots.
        const db_config dns_cfg{.driver_ = driver, .host_ = "localhost", .tls_ = {.mode_ = client_tls_mode::disabled}};
        {
            worker_pool no_bp({.worker_count_ = 1, .blocking_pool_ = static_cast<blocking_pool*>(nullptr)});
            EXPECT_THROW((void)db_client(no_bp.worker(0), dns_cfg), std::invalid_argument);
            no_bp.join();
        }
        {
            peer_type peer(proto, false, peer_type::after_startup::idle, {}, 3);
            auto cfg = peer.config(driver);
            cfg.pool_size_per_worker_ = 3;
            decltype(auto) io = test::new_test_io_context();
            worker_attachment att(io);
            db_client client(att.worker(), cfg);
            cfg.host_ = "invalid";
            cfg.pool_size_per_worker_ = 1;
            test::drive_backend_client(att, client, [](db_client& c) -> task<void> {
                (void)c.executor().query("SELECT 1");
                co_return;
            });
            peer.wait_for_disconnects();
            EXPECT_EQ(peer.startups(), 3U);
        }
        {
            peer_type peer(proto, false, peer_type::after_startup::idle, {}, 2);
            auto cfg = peer.config(driver);
            cfg.pool_size_per_worker_ = 3;
            cfg.connect_timeout_ = 1s;
            decltype(auto) io = test::new_test_io_context();
            worker_attachment att(io);
            db_client client(att.worker(), cfg);
            bool timed_out = false;
            try {
                test::drive_backend_client(att, client, [](db_client&) -> task<void> {
                    ADD_FAILURE();
                    co_return;
                });
            } catch (const db_error& e) {
                timed_out = e.code() == backend_error_code::timeout;
            }
            peer.wait_for_disconnects();
            EXPECT_TRUE(timed_out && peer.startups() == 2U);
        }

        // 2. Cold relative connect timeout, auth cancel/timeout, and native TLS startup cancel/timeout/shutdown.
        {
            peer_type peer(proto);
            worker_pool loops({.worker_count_ = 1});
            db_client client(loops.worker(0), peer.config(driver));
            auto cold = client.connect({.timeout_ = 150ms});
            loops.start();
            std::this_thread::sleep_for(200ms);
            auto fut = loops.worker(0).submit(std::move(cold)).take_value();
            peer.wait_for_startup();
            peer.authenticate();
            fut.wait();
            loops.worker(0).submit(client.shutdown()).take_value().take_value();
            loops.join();
            std::move(fut).take_value();
        }
        for (const bool cancel : {false, true}) {
            peer_type peer(proto);
            auto cfg = peer.config(driver);
            cfg.connect_timeout_ = 5s;
            worker_pool loops({.worker_count_ = 1});
            db_client client(loops.worker(0), cfg);
            stop_source stop;
            operation_options opts{.timeout_ = cancel ? 5s : 200ms, .stop_token_ = stop.token()};
            auto cold = client.connect(opts);
            opts = {};
            loops.start();
            auto fut = loops.worker(0).submit(std::move(cold)).take_value();
            peer.wait_for_startup();
            if (cancel) {
                stop.request_stop();
            }
            fut.wait();
            std::optional<std::error_code> code;
            try {
                std::move(fut).take_value();
            } catch (const db_error& e) {
                code = e.code();
            }
            loops.worker(0).submit(client.shutdown()).take_value().take_value();
            loops.join();
            EXPECT_TRUE(code == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
            peer.authenticate();
            peer.wait_for_disconnects();
        }
        for (const int mode : {0, 1, 2}) {
            decltype(auto) io = test::new_test_io_context();
            blocking_pool bp({.thread_count_ = 1, .queue_capacity_ = 4});
            std::promise<void> rel;
            const auto gate = rel.get_future().share();
            ASSERT_EQ(bp.post([gate] {
                gate.wait();
            }),
                post_status::accepted);
            worker_attachment att(io, {.blocking_pool_ = &bp});
            const auto w = att.worker();
            auto run = [&]() -> task<void> {
                db_client client(w, {.driver_ = driver, .host_ = "127.0.0.1", .tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = "absent-startup-ca.pem"}}}});
                stop_source stop;
                bool finished = false, retired = false;
                task_group g(w);
                g.spawn([](db_client& c, int m, stop_token tok, bool& fin) -> task<void> {
                    try {
                        co_await c.connect({.timeout_ = m == 1 ? 5ms : 2s, .stop_token_ = std::move(tok)});
                        ADD_FAILURE();
                    } catch (const db_error& e) {
                        EXPECT_EQ(e.code(), m == 2 ? backend_error_code::closing : (m == 1 ? backend_error_code::timeout : backend_error_code::cancelled));
                    }
                    fin = true;
                }(client, mode, stop.token(), finished));
                if (mode == 0) {
                    stop.request_stop();
                } else if (mode == 2) {
                    g.spawn([](db_client& c, bool& ret) -> task<void> {
                        co_await c.shutdown();
                        ret = true;
                    }(client, retired));
                }
                (void)co_await sleep_for(w, 20ms);
                EXPECT_FALSE(finished || retired);
                rel.set_value();
                co_await g.join();
                EXPECT_TRUE(finished);
                co_await client.shutdown();
            };
            test::run_worker_tasks(att, run());
            bp.join();
        }

        // 3. Queued DNS lookup honors connect cancel and timeout.
        for (const bool cancel : {false, true}) {
            blocking_pool lookups({.thread_count_ = 1});
            std::promise<void> rel, ent;
            auto rf = rel.get_future().share();
            auto ef = ent.get_future();
            ASSERT_EQ(lookups.post([&ent, rf] {
                ent.set_value();
                rf.wait();
            }),
                post_status::accepted);
            ef.get();
            worker_pool loops({.worker_count_ = 1, .blocking_pool_ = &lookups});
            db_client client(loops.worker(0), {.driver_ = driver, .host_ = "localhost", .port_ = 9, .tls_ = {.mode_ = client_tls_mode::disabled}});
            stop_source stop;
            loops.start();
            auto fut = loops.worker(0).submit(client.connect({.timeout_ = cancel ? 5s : 300ms, .stop_token_ = stop.token()})).take_value();
            for (const auto until = std::chrono::steady_clock::now() + 1s; lookups.stats().queued_ == 0 && std::chrono::steady_clock::now() < until;) {
                std::this_thread::yield();
            }
            if (cancel) {
                stop.request_stop();
            }
            // A cancellation must not wait for the queued lookup to run.
            const bool retired_while_queued = fut.wait_for(5s);
            if (!retired_while_queued) {
                rel.set_value();
                ADD_FAILURE() << "connect did not retire while DNS was queued";
            }
            std::optional<std::error_code> code;
            try {
                std::move(fut).take_value();
            } catch (const db_error& e) {
                code = e.code();
            }
            loops.worker(0).submit(client.shutdown()).take_value().take_value();
            loops.join();
            if (retired_while_queued) {
                rel.set_value();
            }
            lookups.join();
            EXPECT_TRUE(code == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
        }
    }

    // 4. Close-slot wakes unbounded TLS preparation waiter.
    {
        blocking_pool bp({.thread_count_ = 1, .queue_capacity_ = 4});
        worker_pool pool({.worker_count_ = 1, .blocking_pool_ = &bp});
        pool.start();
        auto loop = pool.worker(0);
        std::binary_semaphore ent(0), rel(0);
        auto hold = loop.submit([](worker_ref w, std::binary_semaphore& e, std::binary_semaphore& r) -> task<void> {
            const auto held = co_await run_blocking(w, [&e, &r] {
                e.release();
                r.acquire();
            });
            held.value();
        }(loop, ent, rel))
                        .take_value();
        if (!ent.try_acquire_for(5s)) {
            rel.release();
            std::move(hold).take_value();
            FAIL() << "blocking thread did not enter the TLS preparation gate";
        }
        db_client client(loop, {.driver_ = database_drivers.front(), .host_ = "127.0.0.1", .port_ = 1, .tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = "absent-tls.pem"}}}, .pool_size_per_worker_ = 2, .connect_timeout_ = std::nullopt});
        stop_source stop;
        auto conn = loop.submit([](db_client& c, stop_token tok) -> task<void> {
            try {
                co_await c.connect({.stop_token_ = std::move(tok)});
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), backend_error_code::cancelled);
            }
        }(client, stop.token()))
                        .take_value();
        std::this_thread::sleep_for(50ms);
        stop.request_stop();
        std::this_thread::sleep_for(20ms);
        rel.release();
        EXPECT_TRUE(conn.wait_for(5s));
        std::move(conn).take_value();
        std::move(hold).take_value();
        loop.submit(client.shutdown()).take_value().take_value();
        pool.join();
    }
}

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_pool_mariadb_tx_retirement_unblock_and_extreme_timestamp) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    static_assert(!noexcept(std::declval<const db_field&>().try_as<std::int64_t>()));
    static_assert(!noexcept(std::declval<const db_field&>().try_as<civil_date>()));

    for (const auto status : {std::uint16_t{2}, std::uint16_t{3}, std::uint16_t{0}}) {
        for (int ending = 0; ending < 3; ++ending) {
            std::vector<peer_type::maria_reply> reps{{.column_ = "", .status_ = 3}};
            if (ending == 2) {
                reps.push_back({.error_ = "missing", .code_ = 1146, .sql_state_ = "42S02"});
            }
            reps.push_back({.column_ = "", .status_ = status});
            reps.push_back({.rows_ = {"available"}});
            peer_type peer(std::move(reps), peer_type::after_startup::idle, status == 2 ? 1 : 2);
            test::run_db_client(peer.config(db_driver::mariadb), {}, [ending](db_client& c) -> task<void> {
                const auto ex = c.executor().with_options({.timeout_ = 5s});
                co_await ex.in_transaction([ending](db_transaction& tx) -> task<void> {
                    if (ending == 0) {
                        co_await tx.commit();
                    } else if (ending == 1) {
                        co_await tx.rollback();
                    } else {
                        EXPECT_THROW((void)co_await tx.query("SELECT * FROM missing"), db_error);
                    }
                    EXPECT_FALSE(tx.active());
                });
                const auto rows = co_await ex.query("SELECT v FROM records");
                EXPECT_TRUE(!rows.empty() && rows.front().at("v").as<std::string_view>() == "available");
            });
            EXPECT_EQ(peer.startups(), status == 2 ? 1U : 2U);
        }
    }
    {
        peer_type peer({{.rows_ = {"first"}, .hold_ = 1}, {.rows_ = {"second"}, .batch_ = 2}, {.rows_ = {"third"}}}, peer_type::after_startup::idle);
        pipeline_test::outcome q1, tx_out, q2, q3;
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 16}, [&](db_client& c) -> task<void> {
            const auto ex = c.executor().with_options({.timeout_ = 5s});
            task_group g(c.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM q1", q1));
            g.spawn([](db_client& cl, pipeline_test::outcome& out) -> task<void> {
                try {
                    co_await cl.executor().with_options({.timeout_ = 80ms}).in_transaction([](db_transaction& tx) -> task<void> {
                        co_await tx.rollback();
                    });
                } catch (const db_error& e) {
                    pipeline_test::record_failure(e, out);
                }
            }(c, tx_out));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM q2", q2));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM q3", q3));
            (void)co_await sleep_for(c.worker(), 160ms);
            peer.release_hold(1);
            co_await g.join();
        });
        EXPECT_TRUE(tx_out.error_ == backend_error_code::timeout && q1.value_ == "first" && q2.value_ == "second" && q3.value_ == "third" && peer.startups() == 1U);
    }
    {
        const utc_microseconds hi = std::chrono::sys_days{std::chrono::year{2024} / 1 / 1} + std::chrono::days{65536 * 365};
        const utc_microseconds lo = std::chrono::sys_days{std::chrono::year{2024} / 1 / 1} - std::chrono::days{65536 * 365};
        peer_type peer({{.rows_ = {"ok"}}}, peer_type::after_startup::reaccept);
        test::run_db_client(peer.config(db_driver::mariadb), {}, [hi, lo](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = 5s});
            EXPECT_THROW((void)co_await db.query("SELECT ? AS v", hi), std::out_of_range);
            EXPECT_THROW((void)co_await db.query("SELECT ? AS v", lo), std::out_of_range);
            EXPECT_EQ((co_await db.query("SELECT 'ok' AS v")).size(), 1U);
        });
    }
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_postgresql_live_transaction_modes_and_nested_savepoints) {
    using namespace std::chrono_literals;
    auto cfg = test::live_db_config("RUVIA_PG_TRANSACTION_PORT", db_driver::postgresql);
    if (!cfg) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    cfg->command_timeout_ = 2s;
    test::run_db_client(*cfg, {}, [](db_client& connected) -> task<void> {
        using iso = db_transaction_isolation;
        using acc = db_transaction_access_mode;
        const auto db = connected.executor();
        const auto pid_rows = co_await db.query("SELECT pg_backend_pid() AS pid");
        const auto pid = pid_rows.front().at("pid").as<int>().value();
        (void)co_await db.execute("CREATE TEMP TABLE ruvia_tx_modes (id integer PRIMARY KEY)");
        (void)co_await db.execute("CREATE TEMP TABLE ruvia_sp_items (id integer PRIMARY KEY)");

        const auto expect_modes = [pid](db_transaction& tx, std::string_view iso_n, std::string_view ro, std::string_view def) -> task<void> {
            const auto r = co_await tx.query("SELECT pg_backend_pid() AS pid, current_setting('transaction_isolation') AS iso, current_setting('transaction_read_only') AS ro, current_setting('transaction_deferrable') AS def");
            EXPECT_TRUE(r.front().at("pid").as<int>() == pid && r.front().at("iso").as<std::string_view>() == iso_n && r.front().at("ro").as<std::string_view>() == ro && r.front().at("def").as<std::string_view>() == def);
        };
        for (const bool custom : {false, true}) {
            (void)co_await db.execute(custom ? "SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL REPEATABLE READ, READ ONLY, DEFERRABLE" : "SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL READ COMMITTED, READ WRITE, NOT DEFERRABLE");
            for (const auto& [lvl, name] : std::array{std::pair{iso::default_, custom ? "repeatable read" : "read committed"}, std::pair{iso::read_uncommitted, "read uncommitted"}, std::pair{iso::read_committed, "read committed"}, std::pair{iso::repeatable_read, "repeatable read"}, std::pair{iso::serializable, "serializable"}}) {
                for (const auto mode : {acc::default_, acc::read_write, acc::read_only}) {
                    co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                        co_await expect_modes(tx, name, (mode == acc::read_only || (mode == acc::default_ && custom)) ? "on" : "off", custom ? "on" : "off");
                        co_await tx.rollback();
                    }, {.isolation_ = lvl, .access_mode_ = mode});
                }
            }
        }
        co_await db.in_transaction([&](db_transaction& w) -> task<void> {
            (void)co_await w.execute("SET TRANSACTION NOT DEFERRABLE");
            (void)co_await w.execute("INSERT INTO ruvia_tx_modes VALUES (1)");
            co_await w.commit();
        }, {.isolation_ = iso::read_committed, .access_mode_ = acc::read_write});
        co_await db.in_transaction([&](db_transaction& r) -> task<void> {
            co_await expect_modes(r, "serializable", "on", "on");
            co_await r.savepoint("before_write");
            try {
                (void)co_await r.execute("CREATE TABLE ruvia_ro_probe (id integer)");
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.sqlstate() == "25006");
            }
            co_await r.rollback_to_savepoint("before_write");
            co_await r.commit();
        }, {.isolation_ = iso::serializable, .access_mode_ = acc::read_only});
        (void)co_await db.execute("SET SESSION CHARACTERISTICS AS TRANSACTION ISOLATION LEVEL READ COMMITTED, READ WRITE, NOT DEFERRABLE");
        const auto committed = co_await db.query("SELECT id FROM ruvia_tx_modes ORDER BY id");
        EXPECT_TRUE(committed.size() == 1U && committed.front().at("id").as<int>() == 1);

        constexpr std::string_view ins = "INSERT INTO ruvia_sp_items VALUES ($1)", sel = "SELECT id, pg_backend_pid() AS pid FROM ruvia_sp_items ORDER BY id", stage = "Stage \"Quoted";
        const auto check_rows = [pid](const db_rows& rows, std::initializer_list<int> ids) {
            EXPECT_EQ(rows.size(), ids.size());
            if (rows.size() == ids.size()) {
                auto it = ids.begin();
                for (const auto& r : rows) {
                    EXPECT_TRUE(r.at("id").as<int>() == *it++ && r.at("pid").as<int>() == pid);
                }
            }
        };
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            (void)co_await tx.execute(ins, 1);
            co_await tx.savepoint(stage);
            (void)co_await tx.execute(ins, 2);
            co_await tx.savepoint(stage);
            (void)co_await tx.execute(ins, 3);
            co_await tx.savepoint("child");
            (void)co_await tx.execute(ins, 4);
            co_await tx.rollback_to_savepoint(stage);
            check_rows(co_await tx.query(sel), {1, 2});
            (void)co_await tx.execute(ins, 5);
            co_await tx.rollback_to_savepoint(stage);
            co_await tx.savepoint("child");
            (void)co_await tx.execute(ins, 6);
            co_await tx.release_savepoint(stage);
            check_rows(co_await tx.query(sel), {1, 2, 6});
            EXPECT_THROW((void)co_await tx.execute(ins, 1), db_error);
            EXPECT_TRUE(tx.active());
            co_await tx.rollback_to_savepoint(stage);
            check_rows(co_await tx.query(sel), {1});
            db_query qs, bc;
            qs.select(db_expr::column("id")).from("ruvia_sp_items");
            bc.select(db_expr::column("missing_col").as("count")).from("ruvia_sp_items");
            EXPECT_THROW((void)co_await tx.query_and_count(qs, bc), db_error);
            EXPECT_TRUE(tx.active());
            co_await tx.rollback_to_savepoint(stage);
            (void)co_await tx.execute(ins, 7);
            co_await tx.release_savepoint(stage);
            (void)co_await tx.execute(ins, 8);
            co_await tx.commit();
        });
        check_rows(co_await db.query(sel), {1, 7, 8});
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            co_await tx.savepoint(stage);
            EXPECT_THROW((void)co_await tx.query("COMMIT"), std::invalid_argument);
            EXPECT_FALSE(tx.active());
        });
        db_query qs, mc;
        qs.select(db_expr::column("id")).from("ruvia_sp_items");
        mc.select(db_expr::column("id").as("count")).from("ruvia_sp_items");
        co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
            co_await tx.savepoint(stage);
            EXPECT_THROW((void)co_await tx.query_and_count(qs, mc), conversion_error);
            EXPECT_FALSE(tx.active());
        });
        co_await db.in_transaction([pid](db_transaction& tx) -> task<void> {
            const auto r = co_await tx.query("SELECT pg_backend_pid() AS pid");
            EXPECT_NE(r.front().at("pid").as<int>(), pid);
            co_await tx.commit();
        });

        // A raw ROLLBACK removes the savepoint. PostgreSQL reports idle
        // after rejecting recovery, but the failed lease must not be reused.
        const auto failed_pid = co_await db.in_transaction([](db_transaction& tx) -> task<int> {
            const auto before = co_await tx.query("SELECT pg_backend_pid() AS pid");
            struct callback_failure final {};
            EXPECT_THROW(co_await tx.in_savepoint("lost", [&tx]() -> task<void> {
                (void)co_await tx.execute("ROLLBACK");
                throw callback_failure{};
            }),
                callback_failure);
            EXPECT_FALSE(tx.active());
            co_return before.front().at("pid").as<int>().value();
        });
        const auto after = co_await db.query("SELECT pg_backend_pid() AS pid");
        EXPECT_NE(after.front().at("pid").as<int>(), failed_pid);

        // Fail at COMMIT, after the callback has already returned a result.
        // The replay must release that result before invoking user code again.
        int completed = 0;
        std::weak_ptr<int> previous;
        const auto result = co_await db.in_transaction([&completed, &previous](db_transaction& tx) -> task<std::shared_ptr<int>> {
            if (completed == 0) {
                (void)co_await tx.execute("CREATE TEMP TABLE retry_probe (id integer)");
                (void)co_await tx.execute("CREATE FUNCTION pg_temp.fail_commit() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RAISE serialization_failure; END; $$");
                (void)co_await tx.execute("CREATE CONSTRAINT TRIGGER retry_commit AFTER INSERT ON retry_probe DEFERRABLE INITIALLY DEFERRED FOR EACH ROW EXECUTE FUNCTION pg_temp.fail_commit()");
                (void)co_await tx.execute("INSERT INTO retry_probe VALUES (1)");
            } else {
                EXPECT_TRUE(previous.expired());
            }
            auto value = std::make_shared<int>(++completed);
            previous = value;
            co_return value;
        }, {.max_retries_ = 1, .retry_base_delay_ = 1ms, .retry_max_delay_ = 1ms});
        EXPECT_TRUE(completed == 2 && result && *result == 2);
    });
}

TEST(Ruvia, db_pool_pg_concurrency_waiters_streams_and_expired_deadline) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "ROLLBACK"}, {.rows_ = {"available"}}, {.column_ = "", .command_ = "ROLLBACK"}}, 2);
        auto cfg = peer.config();
        cfg.pool_size_per_worker_ = 2;
        cfg.acquire_timeout_ = 100ms;
        test::run_db_client(cfg, {}, [](db_client& c) -> task<void> {
            auto ex = c.executor();
            tx_signal e1, r1, cl1, e2, r2;
            task_group held(c.worker());
            held.spawn(hold_tx(ex, c.worker(), e1, &r1, &cl1, {}));
            co_await e1.wait(c.worker());
            held.spawn(hold_tx(ex, c.worker(), e2, &r2, nullptr, {}));
            co_await e2.wait(c.worker());
            try {
                (void)co_await ex.query("SELECT exhausted");
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), backend_error_code::timeout);
            }
            stop_source stop;
            task_group pend(c.worker());
            bool cancelled = false;
            pend.spawn([](db_executor e, stop_token tok, bool& out) -> task<void> {
                try {
                    (void)co_await e.with_options({.stop_token_ = std::move(tok)}).query("SELECT cancelled");
                } catch (const db_error& err) {
                    out = err.code() == backend_error_code::cancelled;
                }
            }(ex, stop.token(), cancelled));
            stop.request_stop();
            co_await pend.join();
            EXPECT_TRUE(cancelled);
            r1.notify();
            co_await cl1.wait(c.worker());
            EXPECT_EQ((co_await ex.query("SELECT available")).size(), 1U);
            r2.notify();
            co_await held.join();
        });
        peer.wait_for_disconnects();
        EXPECT_TRUE(peer.startups() == 2U && peer.postgres_parses().size() == 5U && peer.postgres_parses()[3].sql_ == "SELECT available");
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}}, 2);
        auto cfg = peer.config();
        cfg.pool_size_per_worker_ = 2;
        test::run_db_client(cfg, {}, [](db_client& c) -> task<void> {
            auto ex = c.executor();
            tx_signal e1, e2;
            stop_source rel;
            task_group held(c.worker()), pend(c.worker());
            held.spawn(hold_tx(ex, c.worker(), e1, nullptr, nullptr, rel.token()));
            co_await e1.wait(c.worker());
            held.spawn(hold_tx(ex, c.worker(), e2, nullptr, nullptr, rel.token()));
            co_await e2.wait(c.worker());
            bool closing = false;
            pend.spawn([](db_executor e, bool& out) -> task<void> {
                try {
                    (void)co_await e.query("SELECT blocked");
                } catch (const db_error& err) {
                    out = err.code() == backend_error_code::closing;
                }
            }(ex, closing));
            c.request_stop();
            co_await pend.join();
            EXPECT_TRUE(closing);
            rel.request_stop();
            co_await held.join();
        });
        peer.wait_for_disconnects();
    }
    {
        const std::string r0(96, 'a'), r1(128, 'b'), r2(160, 'c');
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "payload", .rows_ = {r0, r1, r2}, .command_ = "SELECT 3"}, {.rows_ = {"first", "second"}, .command_ = "SELECT 2", .deferred_ = true, .first_row_before_hold_ = true}});
        auto cfg = peer.config();
        cfg.read_timeout_.reset();
        stop_source per_call;
        std::optional<std::error_code> stop_err;
        test::run_db_client(cfg, {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto expired = operation_timeout(std::chrono::steady_clock::now() - 1ms);
            EXPECT_THROW(co_await c.executor().with_options({.timeout_ = expired}).in_transaction([](db_transaction&) -> task<void> {
                co_return;
            }),
                db_error);
            auto s = co_await c.executor().query_stream("SELECT payload FROM items");
            EXPECT_EQ((co_await s.read())->at("payload").as<std::string_view>(), std::optional<std::string_view>(r0));
            auto moved = std::move(s);
            const auto m1 = co_await moved.read();
            EXPECT_TRUE(m1 && m1->at("payload").as<std::string_view>() == r1);
            const auto m2 = co_await moved.read();
            EXPECT_TRUE(m2 && m2->at("payload").as<std::string_view>() == r2);
            EXPECT_FALSE(co_await moved.read());
            EXPECT_FALSE(moved.active());
            auto s2 = co_await c.executor().query_stream("SELECT v");
            EXPECT_EQ((co_await s2.read({.stop_token_ = per_call.token()}))->at("v").as<std::string_view>(), "first");
            task_group g(c.worker());
            g.spawn([](db_client& cl) -> task<void> {
                (void)co_await sleep_for(cl.worker(), 20ms);
                cl.request_stop();
            }(c));
            try {
                (void)co_await s2.read({.stop_token_ = per_call.token()});
            } catch (const db_error& e) {
                stop_err = e.code();
            }
            co_await g.join();
        });
        EXPECT_TRUE(!per_call.stop_requested() && (stop_err == backend_error_code::closing || stop_err == backend_error_code::cancelled));
        peer.release_replies();
        peer.wait_for_disconnects();
    }
}
#endif

namespace db_public_contract_test {
template <typename h>
concept has_legacy_free_use_db = requires(h& x, const db_config& cfg) { use_db(x, cfg); };
template <typename e>
concept has_notify_method = requires(const e& x) { x.notify("ch", "p"); };
template <typename tx>
concept has_pg_tx_methods = requires(tx& t) { t.advisory_lock(std::int64_t{1}); } || requires(tx& t) { t.try_advisory_lock(std::int64_t{1}); } || requires(tx& t) { t.declare_cursor("c", "SELECT 1"); } || requires(tx& t) { t.fetch_cursor("c"); } || requires(tx& t) { t.close_cursor("c"); } || requires(tx& t) { t.notify("ch"); };
template <typename r>
concept has_string_subscript = requires(const r& x) { x[std::string_view("c")]; };
template <typename r>
concept has_try_at = requires(const r& x) { x.try_at(std::string_view("c")); };

static_assert(std::is_constructible_v<db_query_cache_backend, std::string>);
static_assert(std::is_constructible_v<db_query_cache_backend, std::shared_ptr<db_query_cache_store>>);
static_assert(!std::is_constructible_v<db_query_cache_backend, std::string, std::shared_ptr<db_query_cache_store>>);
static_assert(!has_legacy_free_use_db<test_app>);
static_assert(!has_notify_method<db_executor> && !has_pg_tx_methods<db_transaction>);
#ifdef RUVIA_ENABLE_POSTGRESQL
static_assert(requires(const db_executor& db, const db_transaction& tx, const db_connection& conn) {
    pg_notify(db, "ch", "p");
    pg_notify(tx, "ch", "p");
    pg_notify(conn, "ch", "p");
    pg_advisory_xact_lock(tx, std::int64_t{1});
    pg_advisory_lock(conn, std::int64_t{1});
    pg_declare_cursor(tx, "c", "SELECT 1");
    pg_fetch_cursor(tx, "c");
    pg_close_cursor(tx, "c");
});
#endif
static_assert(!has_string_subscript<db_row> && !has_try_at<db_row>);

class contract_db_install_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto group = r.group("/contract-db-install");
        group.get("/default", &contract_db_install_controller::check_default);
        group.get("/borrowed", &contract_db_install_controller::query_borrowed);
    }

private:
    task<http_response> check_default(buffered_context& c) {
        try {
            (void)db(c);
            co_return response::text("configured");
        } catch (const db_error& err) {
            if (err.code() == backend_error_code::not_configured) {
                co_return response::text("not_configured");
            }
            throw;
        }
    }
    task<http_response> query_borrowed(buffered_context& c) {
        const auto rows = co_await db(c, "borrowed").query("SELECT 'bound-ok' AS v");
        co_return response::text(rows.front().at("v").as<std::string_view>().value_or(""));
    }
};

}  // namespace db_public_contract_test

TEST(Ruvia, db_expired_exclusive_operations_leave_idle_connection_untouched) {
    using peer_type = test::backend_startup_peer;
    const auto exercise = [](const db_config& config) {
        test::run_db_client(config, {}, [](db_client& client) -> task<void> {
            const auto db = client.executor();
            const auto expired = db.with_options({.timeout_ = operation_timeout(std::chrono::steady_clock::now())});
            try {
                (void)co_await expired.pipeline().execute("UPDATE items SET v = 1").flush();
                ADD_FAILURE() << "expired batch executed";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::timeout);
            }
            try {
                (void)co_await expired.query_stream("SELECT v FROM items");
                ADD_FAILURE() << "expired stream opened";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::timeout);
            }
            const auto rows = co_await db.query("SELECT 'ready' AS v");
            EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").as<std::string_view>() == "ready");
        });
    };
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type pg(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"ready"}}});
    exercise(pg.config(db_driver::postgresql));
    EXPECT_EQ(pg.startups(), 1U);
#endif
#ifdef RUVIA_ENABLE_MARIADB
    peer_type maria({{.rows_ = {"ready"}}}, peer_type::after_startup::idle);
    exercise(maria.config(db_driver::mariadb));
    EXPECT_EQ(maria.startups(), 1U);
#endif
}

TEST(Ruvia, db_dropped_stream_revokes_cold_tasks_and_releases_slot) {
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"held"}}, {.rows_ = {"next"}}}, 2);
#else
    peer_type peer({{.rows_ = {"held"}}, {.rows_ = {"next"}}}, peer_type::after_startup::idle, 2);
#endif
    auto config = retry_test_config(peer);
    config.pool_size_per_worker_ = 1;
    test::run_db_client(config, {}, [](db_client& client) -> task<void> {
        const auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        std::optional<task<std::optional<db_row>>> read;
        std::optional<task<void>> close;
        {
            auto stream = co_await db.query_stream("SELECT 'held' AS v");
            read.emplace(stream.read());
            close.emplace(stream.close());
        }
        const auto rows = co_await db.query("SELECT 'next' AS v");
        EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").as<std::string_view>() == "next");
        EXPECT_THROW((void)co_await std::move(read.value()), std::logic_error);
        EXPECT_THROW(co_await std::move(close.value()), std::logic_error);
    });
    EXPECT_EQ(peer.startups(), 2U);
}

TEST(Ruvia, db_cancelled_exclusive_handoff_preserves_connection_for_next_waiter) {
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"held"}}, {.rows_ = {"next"}}});
#else
    peer_type peer({{.rows_ = {"held"}}, {.rows_ = {"next"}}}, peer_type::after_startup::idle);
#endif
    auto config = retry_test_config(peer);
    config.pool_size_per_worker_ = 1;
    test::run_db_client(config, {}, [](db_client& client) -> task<void> {
        const auto db = client.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        auto stream = co_await db.query_stream("SELECT 'held' AS v");
        EXPECT_TRUE((co_await stream.read()).has_value());
        stop_source stop;
        task_group group(client.worker());
        const auto batch = [&db, &stop]() -> task<void> {
            try {
                (void)co_await db.with_options({.stop_token_ = stop.token()}).pipeline().execute("UPDATE items SET v = 1").flush();
                ADD_FAILURE() << "cancelled batch executed";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::cancelled);
            }
        };
        const auto next = [&db]() -> task<void> {
            const auto rows = co_await db.query("SELECT 'next' AS v");
            EXPECT_TRUE(rows.size() == 1U && rows.front().at("v").as<std::string_view>() == "next");
        };
        group.spawn(batch());
        group.spawn(next());
        // EOF grants the slot to the batch. Stop it before its queued
        // continuation runs, while the next statement still needs the slot.
        EXPECT_FALSE(co_await stream.read());
        stop.request_stop();
        co_await group.join();
    });
    EXPECT_EQ(peer.startups(), 1U);
}

TEST(Ruvia, db_stream_cannot_publish_a_lease_after_request_scope_seals) {
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"row"}, .deferred_ = true}});
#else
    peer_type peer({{.rows_ = {"row"}, .deferred_ = true}}, peer_type::after_startup::idle);
#endif
    class sealed_scope_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.get("/stream", &sealed_scope_controller::stream);
        }

    private:
        task<http_response> stream(buffered_context& c) {
            auto& backend = *c.state().get<peer_type*>();
            const auto services = c.worker_services();
            task_group group(services.worker());
            const auto open = [&c]() -> task<void> {
                (void)co_await db(c).query_stream("SELECT v FROM records");
            };
            group.spawn(open());
            services.capability_scope().seal();
            backend.release_replies();
            try {
                co_await group.join();
            } catch (const db_error& error) {
                if (error.code() == backend_error_code::closing) {
                    co_return response::text("closed");
                }
                throw;
            }
            co_return response::text("published");
        }
    };
    test_app app;
    app.install(use_db(retry_test_config(peer))).use(ruvia::test::provide_state{&peer}).controller<sealed_scope_controller>();
    const auto result = app.dispatch(test_request::get("/stream"));
    EXPECT_EQ(result.body(), "closed");
}

TEST(Ruvia, db_live_pooled_pipeline_records_one_outbound_operation_per_nonempty_flush) {
    bool ran = false;
    for (const auto driver : database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "RUVIA_PG_PREPARED_PORT" : "RUVIA_MARIA_PREPARED_PORT", driver);
        if (!config) {
            continue;
        }
        ran = true;
        test_app app;
        app.install(use_db(*config)).on_not_found([](context& c) -> task<http_response> {
            const auto executor = db(c);
            auto batch = executor.pipeline();
            batch.query("SELECT 1").query("SELECT 2");
            const auto results = co_await batch.flush();
            EXPECT_EQ(results.size(), 2U);
            EXPECT_TRUE((co_await batch.flush()).empty());
            stop_source stop;
            auto cancelled = executor.with_options({.stop_token_ = stop.token()}).pipeline().flush();
            stop.request_stop();
            try {
                (void)co_await std::move(cancelled);
                ADD_FAILURE() << "empty pipeline ignored cancellation";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::cancelled);
            }
            const auto expired = operation_timeout(std::chrono::steady_clock::now());
            try {
                (void)co_await executor.with_options({.timeout_ = expired}).pipeline().flush();
                ADD_FAILURE() << "empty pipeline ignored its deadline";
            } catch (const db_error& error) {
                EXPECT_EQ(error.code(), backend_error_code::timeout);
            }
            const auto* metrics = c.worker_services().io_metrics();
            if (metrics == nullptr) {
                throw std::logic_error("missing request I/O metrics");
            }
            EXPECT_EQ(metrics->find("db").count_, 1U);
            co_await executor.in_transaction([metrics](db_transaction& tx) -> task<void> {
                const auto before = metrics->find("db").count_;
                EXPECT_TRUE((co_await tx.pipeline().flush()).empty());
                EXPECT_EQ(metrics->find("db").count_, before);
            });
            auto stream = co_await executor.query_stream("SELECT 1");
            co_await stream.close();
            const auto closed = metrics->find("db").count_;
            co_await stream.close();
            EXPECT_EQ(metrics->find("db").count_, closed);
            co_return response::text("ok");
        });
        const auto result = app.dispatch(test_request::get("/batch"));
        EXPECT_EQ(result.body(), "ok");
    }
    if (!ran) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT or RUVIA_MARIA_PREPARED_PORT";
    }
}

TEST(Ruvia, db_live_handler_deadline_bounds_registered_and_borrowed_queries) {
    bool ran = false;
    for (const auto driver : database_drivers) {
        const auto config = test::live_db_config(driver == db_driver::postgresql ? "RUVIA_PG_PREPARED_PORT" : "RUVIA_MARIA_PREPARED_PORT", driver);
        if (!config) {
            continue;
        }
        ran = true;
        test::check_backend_handler_deadline<db_client>(
            *config,
            [&config](test_app& app, const db_client& client) {
            app.install(use_db(*config)).install(bind_client(client, "borrowed"));
        },
            [](const context& c, std::string_view alias, operation_options options) {
            return db(c, alias).with_options(std::move(options)).query("SELECT 1");
        });
    }
    if (!ran) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT or RUVIA_MARIA_PREPARED_PORT";
    }
}

TEST(Ruvia, db_host_install_bind_clear_multi_alias_and_owned_value_contracts) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    (void)test::with_context(test_request::get("/cap"), [](context& c) -> task<void> {
        try {
            (void)db(c);
            ADD_FAILURE();
        } catch (const db_error& e) {
            EXPECT_EQ(e.code(), backend_error_code::not_configured);
        }
        co_return;
    });
    const auto os = db_value::owned(std::string(64, 'z'));
    const auto ob = db_value::owned(std::vector<std::byte>{std::byte{0xde}, std::byte{0xad}, std::byte{0xbe}, std::byte{0xef}});
    EXPECT_TRUE(os.type() == db_value_type::string && os.text() == std::string(64, 'z') && ob.type() == db_value_type::bytes && ob.bytes().size() == 4U);
    {
        test_app app;
        app.install(use_db({.driver_ = database_drivers.front(), .host_ = "127.0.0.1", .tls_ = {.mode_ = client_tls_mode::disabled}})).install(clear_db()).controller<db_public_contract_test::contract_db_install_controller>();
        const auto resp = app.dispatch(test_request::get("/contract-db-install/default"));
        EXPECT_TRUE(resp.status() == http_status::ok && resp.body() == "not_configured");
    }
    {
#ifdef RUVIA_ENABLE_POSTGRESQL
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"bound-ok"}}});
        auto cfg = peer.config();
#else
        peer_type peer({{.rows_ = {"bound-ok"}}}, peer_type::after_startup::idle);
        auto cfg = peer.config(db_driver::mariadb);
#endif
        worker_pool pool({.worker_count_ = 1});
        auto loop = pool.worker(0);
        db_client client(loop, cfg);
        pool.start();
        loop.submit(client.connect()).take_value().take_value();
        {
            test_app app(loop);
            app.install(bind_client(client, "borrowed")).controller<db_public_contract_test::contract_db_install_controller>();
            const auto resp = app.dispatch(test_request::get("/contract-db-install/borrowed"));
            EXPECT_TRUE(resp.status() == http_status::ok && resp.body() == "bound-ok");
        }
        loop.submit(client.shutdown()).take_value().take_value();
        pool.join();
    }
    for (const auto driver : database_drivers) {
        const auto proto = driver == db_driver::postgresql ? peer_type::protocol::postgresql : peer_type::protocol::mariadb;
        {
            std::deque<peer_type> peers;
            test_app app;
#ifdef RUVIA_ENABLE_REDIS
            // Replacing the Redis backend by a custom store removes the dependency.
            worker_capability_catalog missing_redis;
            missing_redis.install(use_db(db_registration_config{.config_ = {.driver_ = driver, .tls_ = {.mode_ = client_tls_mode::disabled}}, .query_cache_ = db_query_cache_registration{}}));
            EXPECT_THROW((void)missing_redis.compile(), std::invalid_argument);
            app.install(use_db(db_registration_config{.config_ = {.driver_ = driver, .tls_ = {.mode_ = client_tls_mode::disabled}}, .query_cache_ = db_query_cache_registration{}}));
            EXPECT_THROW((void)app.capabilities().compile(), std::invalid_argument);
            app.install(use_redis({.alias_ = "unrelated", .config_ = {}}));
            EXPECT_THROW((void)app.capabilities().compile(), std::invalid_argument);
            app.install(clear_redis());
#else
            EXPECT_THROW(app.install(use_db(db_registration_config{.config_ = {.driver_ = driver}, .query_cache_ = db_query_cache_registration{}})), std::invalid_argument);
#endif
            EXPECT_THROW(app.install(use_db(db_registration_config{.config_ = {.driver_ = driver}, .query_cache_ = db_query_cache_registration{.backend_ = std::shared_ptr<db_query_cache_store>{}}})), std::invalid_argument);
            EXPECT_THROW(app.install(use_db(db_registration_config{.config_ = {.driver_ = driver}, .query_cache_ = db_query_cache_registration{.backend_ = ""}})), std::invalid_argument);
            peers.emplace_back(proto, false, peer_type::after_startup::idle);
            app.install(use_db(db_registration_config{.config_ = peers.back().config(driver), .query_cache_ = db_query_cache_registration{.backend_ = std::make_shared<query_cache_test::memory_query_cache_store>()}}));
            for (const auto* alias : {"a1", "a2", "a3", "a4"}) {
                peers.emplace_back(proto, false, peer_type::after_startup::idle);
                app.install(use_db(db_registration_config{.alias_ = alias, .config_ = peers.back().config(driver)}));
            }
            app.controller<db_public_contract_test::contract_db_install_controller>();
            const auto resp = app.dispatch(test_request::get("/contract-db-install/default"));
            EXPECT_EQ(resp.body(), "configured");
            for (auto& p : peers) {
                EXPECT_EQ(p.startups(), 1U);
            }
        }
        {
            peer_type ok1(proto, false), ok2(proto, false), fail(proto, true), slow1(proto, true), slow2(proto, true);
            auto mk = [driver](peer_type& p, std::chrono::milliseconds to) {
                auto c = p.config(driver);
                c.connect_timeout_ = to;
                return c;
            };
            test_app app;
            app.install(use_db({.alias_ = "ok1", .config_ = mk(ok1, 5000ms)})).install(use_db({.alias_ = "ok2", .config_ = mk(ok2, 5000ms)})).install(use_db({.alias_ = "fail", .config_ = mk(fail, 150ms)})).install(use_db({.alias_ = "slow1", .config_ = mk(slow1, 10000ms)})).install(use_db({.alias_ = "slow2", .config_ = mk(slow2, 10000ms)})).controller<db_public_contract_test::contract_db_install_controller>();
            const auto t0 = std::chrono::steady_clock::now();
            EXPECT_THROW((void)app.dispatch(test_request::get("/contract-db-install/default")), db_error);
            ok1.wait_for_disconnects();
            ok2.wait_for_disconnects();
            EXPECT_TRUE(std::chrono::steady_clock::now() - t0 < 5s && ok1.startups() == 1U && ok2.startups() == 1U);
        }
    }
}

#ifdef RUVIA_ENABLE_POSTGRESQL
namespace {
class pg_pre_sync_ddl_peer final {
public:
    enum class scenario {
        pooled_batch,
        transaction_batch,
        stream,
    };
    explicit pg_pre_sync_ddl_peer(scenario mode) :
        mode_(mode),
        acceptor_(io_) {
        const asio::ip::tcp::endpoint ep(asio::ip::make_address("127.0.0.1"), 0);
        acceptor_.open(ep.protocol());
        acceptor_.set_option(asio::socket_base::reuse_address(true));
        acceptor_.set_option(asio::socket_base::receive_buffer_size(4096));
        acceptor_.bind(ep);
        acceptor_.listen();
        port_ = acceptor_.local_endpoint().port();
        asio::co_spawn(io_, accept_connections(), [this](std::exception_ptr failure) {
            test::check_backend_peer("PostgreSQL DDL accept", failure, !acceptor_.is_open());
        });
        worker_ = std::thread([this] {
            io_.run();
        });
    }
    ~pg_pre_sync_ddl_peer() noexcept {
        stop();
        if (worker_.joinable()) {
            worker_.join();
        }
    }
    db_config config() const {
        return {.driver_ = db_driver::postgresql, .host_ = "127.0.0.1", .port_ = port_, .username_ = "test", .password_ = "test", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "test", .pool_size_per_worker_ = connection_count(), .statement_policy_ = db_statement_policy::cached};
    }
    void stop() noexcept {
        if (!std::exchange(stopping_, true)) {
            stall_.release();
            asio::post(io_, [this] {
                std::error_code ec;
                acceptor_.close(ec);
            });
        }
    }
    std::atomic<bool> saw_ddl_parse_{false}, saw_commit_parse_{false}, saw_sync_on_ddl_{false}, third_described_{false};

private:
    std::size_t connection_count() const noexcept {
        return mode_ == scenario::stream ? 1U : 2U;
    }
    struct pg_msg {
        char type_{'\0'};
        std::string body_{};
    };
    static std::uint32_t be32(const unsigned char* d) noexcept {
        return (std::uint32_t{d[0]} << 24) | (std::uint32_t{d[1]} << 16) | (std::uint32_t{d[2]} << 8) | d[3];
    }
    static void put16(std::string& o, std::uint16_t v) {
        o.append({static_cast<char>(v >> 8), static_cast<char>(v & 0xffU)});
    }
    static void put32(std::string& o, std::uint32_t v) {
        for (int s = 24; s >= 0; s -= 8) {
            o.push_back(static_cast<char>((v >> s) & 0xffU));
        }
    }
    static void put_msg(std::string& o, char t, std::string_view p) {
        o.push_back(t);
        put32(o, static_cast<std::uint32_t>(p.size() + 4U));
        o.append(p);
    }
    static pg_msg read_msg(asio::ip::tcp::socket& s) {
        std::array<unsigned char, 5> h{};
        asio::read(s, asio::buffer(h));
        const auto length = be32(h.data() + 1);
        if (length < 4) {
            throw std::runtime_error("invalid PostgreSQL DDL message length");
        }
        pg_msg m{static_cast<char>(h[0]), {}};
        m.body_.resize(length - 4U);
        asio::read(s, asio::buffer(m.body_));
        return m;
    }
    static std::string_view parse_sql(const pg_msg& m) noexcept {
        const auto a = m.body_.find('\0'), b = a == std::string::npos ? a : m.body_.find('\0', a + 1U);
        return b == std::string::npos ? std::string_view{} : std::string_view(m.body_).substr(a + 1U, b - a - 1U);
    }
    static void do_startup(asio::ip::tcp::socket& s) {
        for (;;) {
            std::array<unsigned char, 4> lb{};
            asio::read(s, asio::buffer(lb));
            const auto length = be32(lb.data());
            if (length < 8 || length > 65536) {
                throw std::runtime_error("invalid PostgreSQL DDL startup length");
            }
            std::vector<unsigned char> body(length - 4U);
            asio::read(s, asio::buffer(body));
            if (const auto code = be32(body.data()); code == 80877103U || code == 80877104U) {
                const char no = 'N';
                asio::write(s, asio::buffer(&no, 1));
                continue;
            }
            break;
        }
        std::string out;
        put_msg(out, 'R', std::string(4, '\0'));
        for (const auto& [k, v] : std::array{std::pair{"server_version", "16.6"}, std::pair{"server_encoding", "UTF8"}, std::pair{"client_encoding", "UTF8"}, std::pair{"DateStyle", "ISO, MDY"}, std::pair{"integer_datetimes", "on"}, std::pair{"standard_conforming_strings", "on"}, std::pair{"TimeZone", "UTC"}}) {
            put_msg(out, 'S', std::string(k) + '\0' + v + '\0');
        }
        std::string key;
        put32(key, 1);
        put32(key, 2);
        put_msg(out, 'K', key);
        put_msg(out, 'Z', "I");
        asio::write(s, asio::buffer(out));
    }
    static bool serve_sync(asio::ip::tcp::socket& s, std::span<const std::string_view> cols, std::span<const std::string_view> row, std::string_view tag, char st, std::atomic<bool>* saw_desc = nullptr, std::optional<pg_msg> init = std::nullopt) {
        std::string out;
        for (;;) {
            const auto m = init ? std::move(*init) : read_msg(s);
            init.reset();
            if (m.type_ == 'X') {
                return false;
            }
            if (m.type_ == 'C') {
                put_msg(out, '3', {});
            } else if (m.type_ == 'P') {
                put_msg(out, '1', {});
            } else if (m.type_ == 'B') {
                put_msg(out, '2', {});
            } else if (m.type_ == 'D') {
                if (!m.body_.empty() && m.body_[0] == 'S') {
                    if (saw_desc != nullptr) {
                        saw_desc->store(true, std::memory_order_release);
                    }
                    std::string pd;
                    put16(pd, 1);
                    put32(pd, 20);
                    put_msg(out, 't', pd);
                }
                if (cols.empty()) {
                    put_msg(out, 'n', {});
                } else {
                    std::string p;
                    put16(p, static_cast<std::uint16_t>(cols.size()));
                    for (const auto c : cols) {
                        p.append(c).push_back('\0');
                        put32(p, 0);
                        put16(p, 0);
                        put32(p, 25);
                        put16(p, 0xffffU);
                        put32(p, 0xffffffffU);
                        put16(p, 0);
                    }
                    put_msg(out, 'T', p);
                }
            } else if (m.type_ == 'E') {
                if (!row.empty()) {
                    std::string p;
                    put16(p, static_cast<std::uint16_t>(row.size()));
                    for (const auto v : row) {
                        put32(p, static_cast<std::uint32_t>(v.size()));
                        p.append(v);
                    }
                    put_msg(out, 'D', p);
                }
                put_msg(out, 'C', std::string(tag) + '\0');
            } else if (m.type_ == 'S') {
                put_msg(out, 'Z', std::string_view(&st, 1));
                asio::write(s, asio::buffer(out));
                return true;
            }
        }
    }
    void serve_connection(asio::ip::tcp::socket s) {
        do_startup(s);
        auto first = read_msg(s);
        if (first.type_ == 'X') {
            return;
        }
        if (first.type_ == 'P' && parse_sql(first).starts_with("SELECT * FROM items")) {
            const std::array<std::string_view, 1> c1{"v"}, r1{"v1"}, r2{"v2"};
            const std::array<std::string_view, 2> c2{"v", "extra"}, r3{"v3", "added"};
            if (!serve_sync(s, c1, r1, "SELECT 1", 'I', nullptr, std::move(first)) || !serve_sync(s, c1, r2, "SELECT 1", 'I')) {
                return;
            }
            if (mode_ == scenario::stream) {
                if (!serve_sync(s, {}, {}, "ALTER TABLE", 'I')) {
                    return;
                }
            } else if (!serve_sync(s, {}, {}, "BEGIN", 'T') || !serve_sync(s, {}, {}, "ROLLBACK", 'I')) {
                return;
            }
            if (serve_sync(s, c2, r3, "SELECT 1", 'I', &third_described_)) {
                while (read_msg(s).type_ != 'X') {
                }
            }
            return;
        }
        const bool in_tx = mode_ == scenario::transaction_batch;
        if (in_tx && !serve_sync(s, {}, {}, "BEGIN", 'T', nullptr, std::move(first))) {
            return;
        }
        bool use_first = !in_tx;
        for (std::size_t execs = 0; execs < (in_tx ? 1U : 2U);) {
            const auto m = std::exchange(use_first, false) ? std::move(first) : read_msg(s);
            if (m.type_ == 'X') {
                return;
            }
            if (m.type_ == 'P') {
                const auto sql = parse_sql(m);
                if (sql.starts_with("ALTER TABLE")) {
                    saw_ddl_parse_.store(true, std::memory_order_release);
                } else if (sql == "COMMIT") {
                    saw_commit_parse_.store(true, std::memory_order_release);
                }
            } else if (m.type_ == 'E') {
                ++execs;
            } else if (m.type_ == 'S') {
                saw_sync_on_ddl_.store(true, std::memory_order_release);
                return;
            }
        }
        stall_.acquire();
    }
    asio::awaitable<void> accept_connections() {
        for (std::size_t i = 0; i < connection_count(); ++i) {
            auto socket = co_await acceptor_.async_accept(asio::use_awaitable);
            sessions_.emplace_back([this, sock = std::move(socket)]() mutable {
                try {
                    serve_connection(std::move(sock));
                } catch (...) {
                    test::check_backend_peer("PostgreSQL DDL session", std::current_exception(), false);
                }
            });
        }
    }
    scenario mode_;
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    std::uint16_t port_{0};
    bool stopping_{false};
    std::binary_semaphore stall_{0};
    std::vector<std::jthread> sessions_;
    std::thread worker_;
};
}  // namespace

TEST(Ruvia, db_postgresql_stream_rejected_ddl_refreshes_prepared_shape) {
    pg_pre_sync_ddl_peer peer(pg_pre_sync_ddl_peer::scenario::stream);
    test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [](db_client& c) -> task<void> {
        const auto db = c.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        constexpr std::string_view sql = "SELECT * FROM items WHERE id = $1";
        (void)co_await db.query(sql, std::int64_t{1});
        (void)co_await db.query(sql, std::int64_t{1});
        EXPECT_THROW((void)co_await db.query_stream("ALTER TABLE items ADD COLUMN extra TEXT"), std::invalid_argument);
        const auto after = co_await db.query(sql, std::int64_t{1});
        EXPECT_EQ(after.front().at("extra").as<std::string_view>(), "added");
    });
    EXPECT_TRUE(peer.third_described_.load());
}

TEST(Ruvia, db_postgresql_pipeline_flushed_ddl_timeout_before_sync_increments_ddl_epoch) {
    using namespace std::chrono_literals;
    constexpr std::string_view cached_sql = "SELECT * FROM items WHERE id = $1";
    const std::string big(256U * 1024U, 'x');
    for (const bool in_tx : {false, true}) {
        pg_pre_sync_ddl_peer peer(in_tx ? pg_pre_sync_ddl_peer::scenario::transaction_batch : pg_pre_sync_ddl_peer::scenario::pooled_batch);
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            const auto db = c.executor().with_options({.timeout_ = 5s});
            const auto r1 = co_await db.query(cached_sql, std::int64_t{1}), r2 = co_await db.query(cached_sql, std::int64_t{1});
            EXPECT_TRUE(r1.front()[0].as<std::string_view>() == "v1" && r2.front()[0].as<std::string_view>() == "v2");
            co_await db.in_transaction([&](db_transaction& hold) -> task<void> {
                const auto stall = [&](db_pipeline& b) -> task<void> {
                    b.execute("ALTER TABLE items ADD COLUMN extra TEXT");
                    if (!in_tx) {
                        b.execute("COMMIT");
                    }
                    for (int i = 0; i < 16; ++i) {
                        b.execute("SELECT $1", big);
                    }
                    try {
                        (void)co_await b.flush();
                        ADD_FAILURE();
                    } catch (const db_error& e) {
                        EXPECT_EQ(e.code(), backend_error_code::timeout);
                    }
                };
                const auto ddl_deadline = operation_timeout(std::chrono::steady_clock::now() + 150ms);
                if (in_tx) {
                    co_await db.in_transaction([&](db_transaction& ddl_tx) -> task<void> {
                        auto b = ddl_tx.with_options({.timeout_ = ddl_deadline}).pipeline();
                        co_await stall(b);
                    });
                } else {
                    auto b = db.with_options({.timeout_ = ddl_deadline}).pipeline();
                    co_await stall(b);
                }
                co_await hold.rollback();
            });
            const auto after = co_await db.query(cached_sql, std::int64_t{1});
            EXPECT_TRUE(after.column_names().size() == 2U && after.front().at("v").as<std::string_view>() == "v3" && after.front().at("extra").as<std::string_view>() == "added");
        });
        peer.stop();
        EXPECT_TRUE(peer.saw_ddl_parse_.load() && !peer.saw_sync_on_ddl_.load() && peer.third_described_.load());
        if (!in_tx) {
            EXPECT_TRUE(peer.saw_commit_parse_.load());
        }
    }
}
#endif
