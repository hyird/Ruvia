#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <future>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include <asio.hpp>
#include <asio/ssl.hpp>
#include <gtest/gtest.h>

#include "db/backend_peer_result.h"
#include "db_test_harness.h"
#include "http_server_fixture.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/db_client.h"
#include "ruvia/db_migration.h"
#include "ruvia/stop_token.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace {
using namespace ruvia;
using ruvia::test::database_drivers;

[[nodiscard]] db_config test_db_config() {
#ifdef RUVIA_ENABLE_MARIADB
    return {.driver_ = db_driver::mariadb};
#else
    return {.driver_ = db_driver::postgresql};
#endif
}

struct migrator_loop final {
    worker_pool loops_{{.worker_count_ = 1}};
    [[nodiscard]] worker_ref worker() const {
        return loops_.worker(0);
    }
};

}  // namespace

TEST(Ruvia, db_error_and_config_validation_contracts) {
    using namespace std::string_literals;
    using namespace std::chrono_literals;
    const db_error timeout(backend_error_code::timeout, db_driver::mariadb, "timeout", {.kind_ = db_error_kind::statement_timeout, .vendor_code_ = 1205, .sqlstate_ = "HY000"});
    const db_error unique_v(backend_error_code::command_failed, db_driver::postgresql, "dup", {.kind_ = db_error_kind::unique_violation, .sqlstate_ = "23505", .constraint_name_ = "uq_jobs_key"});
    const db_error cancelled(backend_error_code::cancelled, db_driver::postgresql, "cancelled");
    const db_error closing(backend_error_code::closing, db_driver::mariadb, "closing");
    const db_error io_fail(backend_error_code::io_error, db_driver::postgresql, "io");
    EXPECT_TRUE(timeout.code() == backend_error_code::timeout && timeout.code() == std::errc::timed_out && timeout.kind() == db_error_kind::statement_timeout && timeout.vendor_code() == 1205 && timeout.sqlstate() == "HY000");
    EXPECT_TRUE(unique_v.kind() == db_error_kind::unique_violation && unique_v.driver() == db_driver::postgresql && unique_v.sqlstate() == "23505" && unique_v.constraint_name() == "uq_jobs_key" && !unique_v.vendor_code());
    EXPECT_TRUE(cancelled.code() == std::errc::operation_canceled && !cancelled.vendor_code() && !cancelled.sqlstate() && !cancelled.constraint_name());
    EXPECT_TRUE(closing.code().category() == unique_v.code().category() && io_fail.kind() == db_error_kind::connection_lost && static_cast<bool>(make_error_code(backend_error_code::not_configured)));
    for (const auto* err : {&timeout, &cancelled, &unique_v}) {
        try {
            throw *err;
        } catch (const db_error& d) {
            EXPECT_TRUE(d.code() == err->code() && d.kind() == err->kind() && d.driver() == err->driver() && d.vendor_code() == err->vendor_code() && d.sqlstate() == err->sqlstate() && d.constraint_name() == err->constraint_name());
        }
    }

    const migrator_loop loop;
    for (const auto driver : database_drivers) {
        db_config cfg{.driver_ = driver};
        for (const auto field : {&db_config::connect_timeout_, &db_config::read_timeout_, &db_config::write_timeout_, &db_config::command_timeout_, &db_config::acquire_timeout_, &db_config::transaction_timeout_}) {
            for (const auto bad : {0ms, -1ms}) {
                cfg.*field = bad;
                EXPECT_THROW((void)db_client(loop.worker(), cfg), std::invalid_argument);
                EXPECT_THROW((void)db_migrator(loop.worker(), cfg), std::invalid_argument);
            }
            (cfg.*field).reset();
        }
        EXPECT_THROW((void)db_client(loop.worker(), {.driver_ = driver, .port_ = 0}), std::invalid_argument);
        const std::string overlong(driver == db_driver::postgresql ? 64U : 65U, 'a');
        EXPECT_THROW((void)db_migrator(loop.worker(), {.driver_ = driver}, {.table_ = "invalid-table-name"}), std::invalid_argument);
        EXPECT_THROW((void)db_migrator(loop.worker(), {.driver_ = driver}, {.table_ = overlong}), std::invalid_argument);
    }
    for (const auto bad : {0ms, -1ms}) {
        EXPECT_THROW((void)db_migrator(loop.worker(), test_db_config(), {.lock_timeout_ = bad}), std::invalid_argument);
    }
    for (const auto field : {&db_config::username_, &db_config::password_, &db_config::database_}) {
        auto cfg = test_db_config();
        cfg.tls_.mode_ = client_tls_mode::disabled;
        cfg.*field = "app\0suffix"s;
        EXPECT_THROW((void)db_migrator(loop.worker(), cfg, {}), std::exception);
    }
    for (const std::string_view host : {"bad_name", "1.2.3.999", "host..example", "-host.example"}) {
        auto cfg = test_db_config();
        cfg.host_ = host;
        cfg.tls_.mode_ = client_tls_mode::disabled;
        EXPECT_THROW((void)db_migrator(loop.worker(), cfg, {}), std::exception);
    }
}

TEST(Ruvia, db_migrator_input_sql_and_loop_validation) {
    using namespace std::chrono_literals;
    const migrator_loop loop;
    // 1. Duplicate/control-char IDs, embedded NUL SQL, host-bridge from worker rejected.
    const db_migrator m(loop.worker(), test_db_config());
    const std::array dup_plan{db_migration{{.id_ = "Version_001", .sql_ = "SELECT 1"}}, db_migration{{.id_ = "version_001", .sql_ = "SELECT 2"}}};
    EXPECT_THROW((void)m.migrate(dup_plan), std::invalid_argument);
    for (const auto id : {"\fversion", "version\v"}) {
        const std::array plan{db_migration{{.id_ = id, .sql_ = "SELECT 1"}}};
        EXPECT_THROW((void)m.migrate(plan), std::invalid_argument);
    }
    const std::array nul_plan{db_migration{{.id_ = "001", .sql_ = std::string("SELECT 1\0", 9)}}};
    EXPECT_THROW((void)db_migrator::run(test_db_config(), nul_plan), std::invalid_argument);

    {
        migrator_loop worker;
        worker.loops_.start();
        worker.worker().submit([]() -> task<void> {
            stop_source s;
            s.request_stop();
            EXPECT_THROW((void)db_migrator::run(test_db_config(), {}, {}, {.stop_token_ = s.token()}), std::logic_error);
            co_return;
        }())
            .take_value()
            .take_value();
        worker.loops_.join();
    }

    // 2. SQL trivia vs executable comments & multi-statement splitting per dialect.
    for (const auto driver : database_drivers) {
        const auto check_sql = [driver](std::string_view sql) -> std::string {
            const std::array plan{db_migration{{.id_ = "001", .sql_ = std::string(sql)}}};
            stop_source s;
            s.request_stop();
            try {
                (void)db_migrator::run({.driver_ = driver}, plan, {}, {.stop_token_ = s.token()});
                ADD_FAILURE();
            } catch (const std::invalid_argument& e) {
                return e.what();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), backend_error_code::cancelled);
            }
            return {};
        };
        EXPECT_EQ(check_sql(" \t\f\v; /* ordinary comment */;\r\n"), "database migration SQL must not be empty");
        EXPECT_EQ(check_sql("CREATE TABLE t (a INT);\f\v /* ordinary comment */"), "");
        const std::string empty_err = driver == db_driver::mariadb ? "" : "database migration SQL must not be empty";
        EXPECT_EQ(check_sql("/*!40101 CREATE TABLE t (a INT) */;"), empty_err);
        EXPECT_EQ(check_sql("/*M!100000 CREATE TABLE t (a INT) */;"), empty_err);
        const std::string multi_err = driver == db_driver::mariadb ? "database migration must contain exactly one SQL statement" : "";
        EXPECT_EQ(check_sql("CREATE TABLE a (v INT); /*M!100000 CREATE TABLE b (v INT) */"), multi_err);
        if (driver == db_driver::postgresql) {
            EXPECT_EQ(check_sql("SELECT a ` 1; DROP TABLE t"), "database migration must contain exactly one SQL statement");
        } else {
            EXPECT_EQ(check_sql("SELECT `a;b` FROM t"), "");
            EXPECT_EQ(check_sql("SELECT `a;b` FROM t; SELECT 2"), "database migration must contain exactly one SQL statement");
            EXPECT_EQ(check_sql("CREATE TABLE t (a INT);--"), "");
            EXPECT_EQ(check_sql("--"), "database migration SQL must not be empty");
            EXPECT_EQ(check_sql("SELECT 1;--x"), "database migration must contain exactly one SQL statement");
        }
    }

#ifdef RUVIA_ENABLE_POSTGRESQL
    for (const auto to : {timeout_duration(std::chrono::duration<std::uint64_t, std::milli>{std::numeric_limits<std::uint64_t>::max()}), timeout_duration(std::chrono::milliseconds{std::int64_t{std::numeric_limits<std::int32_t>::max()} + 1})}) {
        EXPECT_THROW((void)db_migrator(loop.worker(), {.driver_ = db_driver::postgresql}, {.lock_timeout_ = to}), std::invalid_argument);
    }
    EXPECT_THROW((void)db_migrator(worker_ref{}, {.driver_ = db_driver::postgresql}), std::invalid_argument);
    worker_pool no_bp({.worker_count_ = 2, .blocking_pool_ = static_cast<blocking_pool*>(nullptr)});
    EXPECT_THROW((void)db_migrator(no_bp.worker(0), {.driver_ = db_driver::postgresql, .host_ = "db.example"}), std::invalid_argument);
    const db_migrator bound(no_bp.worker(0), {.driver_ = db_driver::postgresql, .host_ = "127.0.0.1", .tls_ = {.mode_ = client_tls_mode::disabled}});
    auto mig = bound.migrate({});
    no_bp.start();
    auto wrong_loop = no_bp.worker(1).submit(std::move(mig)).take_value();
    wrong_loop.wait();
    no_bp.join();
    EXPECT_THROW((void)std::move(wrong_loop).take_value(), std::logic_error);

    test::backend_startup_peer peer;
    auto cfg = peer.config();
    cfg.username_ = "test";
    stop_source stopped;
    stopped.request_stop();
    try {
        (void)db_migrator::run(cfg, {}, {}, {.stop_token_ = stopped.token()});
        ADD_FAILURE();
    } catch (const db_error& e) {
        EXPECT_EQ(e.code(), backend_error_code::cancelled);
    }
    for (const auto bad : {0ms, -1ms}) {
        EXPECT_THROW((void)db_migrator::run(cfg, {}, {}, {.timeout_ = bad}), std::invalid_argument);
    }
    EXPECT_EQ(peer.startups(), 0U);
#endif
}

namespace db_migration_live_tests {
class migration_live_test : public ::testing::TestWithParam<db_driver> {
protected:
    void SetUp() override {
        config_.driver_ = GetParam();
        const auto* env = config_.driver_ == db_driver::postgresql ? "MIGRATION_PG_PORT" : "MIGRATION_MARIA_PORT";
        const auto port = test::backend_port(env);
        if (!port) {
            GTEST_SKIP() << "Set " << env << " to the isolated migration integration database port";
        }
        config_.port_ = port_number(*port);
    }
    void TearDown() override {
        if (!drop_sql_.empty()) {
            reset_tables(drop_sql_);
        }
    }
    db_migration_report migrate(std::span<const db_migration> plan) const {
        return db_migrator::run(config_, plan, {.table_ = history_, .lock_timeout_ = std::chrono::seconds(2)}, {.timeout_ = std::chrono::seconds(30)});
    }
    void expect_report(std::span<const db_migration> plan, std::initializer_list<std::string_view> applied, std::initializer_list<std::string_view> skipped) const {
        const auto r = migrate(plan);
        EXPECT_TRUE(std::ranges::equal(r.applied(), applied) && std::ranges::equal(r.skipped(), skipped) && r.changed() == (applied.size() != 0));
    }
    void expect_amounts(std::initializer_list<int> amounts) const {
        use_database([&](db_executor& db) -> task<void> {
            const auto rows = co_await db.query("SELECT amount FROM " + items_ + " ORDER BY id");
            EXPECT_EQ(rows.size(), amounts.size());
            if (rows.size() == amounts.size()) {
                std::size_t idx = 0;
                for (const int a : amounts) {
                    EXPECT_EQ(rows[idx++][0].as<int>(), a);
                }
            }
        });
    }
    template <typename cb_type>
    void use_database(cb_type&& cb) const {
        test::run_db_client(config_, {}, [&](db_client& connected) -> task<void> {
            auto db = connected.executor();
            if (config_.driver_ == db_driver::mariadb) {
                (void)co_await db.execute("SET SESSION autocommit = 1");
            }
            co_await cb(db);
        });
    }
    void reset_tables(std::string sql) {
        drop_sql_ = std::move(sql);
        use_database([&](db_executor& db) -> task<void> {
            (void)co_await db.execute(drop_sql_);
        });
    }
    void reset_lifecycle_tables() {
        reset_tables("DROP TABLE IF EXISTS " + items_ + ", " + history_);
    }

    db_config config_{.username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia"};
    const std::string items_ = test::isolated_name("ruvia_test_lifecycle_items");
    const std::string history_ = test::isolated_name("ruvia_test_lifecycle_history");

private:
    std::string drop_sql_;
};

TEST_P(migration_live_test, preserves_committed_batches_across_failed_and_repeated_startups) {
    reset_lifecycle_tables();
    const std::array plan{
        db_migration{{.id_ = "z_create", .sql_ = "CREATE TABLE " + items_ + " (id INT PRIMARY KEY, amount INT NOT NULL)"}},
        db_migration{{.id_ = "a_seed", .sql_ = "INSERT INTO " + items_ + " VALUES (1, 10)"}},
        db_migration{{.id_ = "b_extend", .sql_ = "INSERT INTO " + items_ + " VALUES (2, 20)"}},
        db_migration{{.id_ = "c_finalize", .sql_ = "INSERT INTO " + items_ + " VALUES (3, 30)"}},
    };
    expect_report({}, {}, {});
    expect_report(std::span(plan).first(2), {"z_create", "a_seed"}, {});
    auto bad = plan;
    bad[2] = db_migration{{.id_ = "b_extend", .sql_ = "INSERT INTO " + items_ + " VALUES (2, 20), (1, 99)"}};
    try {
        (void)migrate(bad);
        FAIL();
    } catch (const db_error& e) {
        EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.sqlstate() == (GetParam() == db_driver::postgresql ? "23505" : "23000"));
    }
    expect_amounts({10});
    expect_report(plan, {"b_extend", "c_finalize"}, {"z_create", "a_seed"});
    expect_report({}, {}, {});
    expect_report(plan, {}, {"z_create", "a_seed", "b_extend", "c_finalize"});
    const db_migration added{{.id_ = "d_new", .sql_ = "INSERT INTO " + items_ + " VALUES (4, 40)"}};
    EXPECT_THROW((void)migrate(std::array{plan[0], added, plan[1], plan[2], plan[3]}), std::runtime_error);
    EXPECT_THROW((void)migrate(std::array{plan[0], plan[2], plan[3], added}), std::runtime_error);
    expect_amounts({10, 20, 30});
    expect_report(plan, {}, {"z_create", "a_seed", "b_extend", "c_finalize"});
}

TEST_P(migration_live_test, preserves_successful_ddl_before_a_rejected_migration) {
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
                std::size_t idx = 0;
                for (const auto& vals : expected) {
                    for (std::size_t c = 0; c < 3; ++c) {
                        EXPECT_EQ(rows[idx][c].as<int>(), vals[c]);
                    }
                    ++idx;
                }
            }
        });
    };
    expect_report(std::span(plan).first(2), {"z_create", "a_seed"}, {});
    expect_report(std::span(plan).first(2), {}, {"z_create", "a_seed"});
    try {
        (void)migrate(plan);
        FAIL();
    } catch (const db_error& e) {
        const bool maria = GetParam() == db_driver::mariadb;
        EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.driver() == GetParam() && e.sqlstate() == (maria ? "42S21" : "42701"));
        if (maria) {
            EXPECT_EQ(e.vendor_code(), 1060);
        }
    }
    expect_rows({{1, 10, 20}});
    expect_report(std::span(plan).first(3), {}, {"z_create", "a_seed", "z_add_total"});
    plan[3] = db_migration{{.id_ = "a_set_default", .sql_ = "ALTER TABLE " + items_ + " ALTER COLUMN total SET DEFAULT 30"}};
    expect_report(plan, {"a_set_default", "b_append"}, {"z_create", "a_seed", "z_add_total"});
    expect_rows({{1, 10, 20}, {2, 40, 30}});
}

TEST_P(migration_live_test, serializes_deployers_and_releases_session_locks) {
    const auto queue_history = test::isolated_name("ruvia_test_queue_history");
    reset_tables("DROP TABLE IF EXISTS " + queue_history);
    const bool pg = GetParam() == db_driver::postgresql;
    const auto gate = test::isolated_name("ruvia_test_lifecycle_gate");
    const std::string acquire = pg ? "SELECT pg_advisory_lock(hashtext($g$" + gate + "$g$))" : "SELECT GET_LOCK('" + gate + "', 5)";
    const std::string mig_sql = pg ? "DO $$ BEGIN PERFORM pg_advisory_lock(hashtext($g$" + gate + "$g$)); END $$" : "DO GET_LOCK('" + gate + "', 5)";
    const std::string waiters = pg
        ? "SELECT COUNT(*), COUNT(CASE WHEN query = '" + mig_sql + "' THEN 1 END) FROM pg_stat_activity WHERE datname = current_database() AND wait_event = 'advisory' AND (query = '" + mig_sql + "' OR pg_blocking_pids(pid) && ARRAY(SELECT pid FROM pg_stat_activity WHERE query = '" + mig_sql + "'))"
        : "SELECT COUNT(*), COUNT(CASE WHEN INFO = 'DO GET_LOCK(''" + gate + "'', 5)' THEN 1 END) FROM information_schema.PROCESSLIST WHERE DB = DATABASE() AND STATE = 'User lock'";

    const std::array plan{db_migration{{.id_ = "take_gate", .sql_ = mig_sql}}};
    auto cfg1 = config_;
    cfg1.command_timeout_ = std::chrono::seconds(5);
    auto cfg2 = cfg1;
    if (pg) {
        cfg2.database_.clear();
    }
    const auto run_plan = [&](const db_config& cfg) {
        return db_migrator::run(cfg, plan, {.table_ = queue_history, .lock_timeout_ = std::chrono::seconds(5)}, {.timeout_ = std::chrono::seconds(6)});
    };
    const auto take_gate = [&](db_executor& db) -> task<void> {
        const auto rows = co_await db.query(acquire);
        if (!pg) {
            EXPECT_EQ(rows[0][0].as<bool>(), true);
        }
    };
    const auto wait_for = [&](db_executor& db, std::uint64_t total) -> task<std::optional<std::uint64_t>> {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
        do {
            const auto rows = co_await db.query(waiters);
            if (rows[0][0].as<std::uint64_t>() == total) {
                co_return rows[0][1].as<std::uint64_t>();
            }
            (void)co_await sleep_for(db.worker(), std::chrono::milliseconds(10));
        } while (std::chrono::steady_clock::now() < deadline);
        co_return std::nullopt;
    };

    std::future<db_migration_report> first, second;
    use_database([&](db_executor& db) -> task<void> {
        co_await take_gate(db);
        first = std::async(std::launch::async, [&] {
            return run_plan(cfg1);
        });
        EXPECT_EQ(co_await wait_for(db, 1), std::uint64_t{1});
        second = std::async(std::launch::async, [&] {
            return run_plan(cfg2);
        });
        EXPECT_EQ(co_await wait_for(db, 2), std::uint64_t{1});
    });
    constexpr std::array expected{std::string_view("take_gate")};
    const auto a = first.get(), s = second.get();
    EXPECT_TRUE(std::ranges::equal(a.applied(), expected) && a.skipped().empty());
    EXPECT_TRUE(s.applied().empty() && std::ranges::equal(s.skipped(), expected));
    use_database(take_gate);
}

INSTANTIATE_TEST_SUITE_P(database, migration_live_test, ::testing::ValuesIn(database_drivers), test::database_driver_name);
}  // namespace db_migration_live_tests

TEST(Ruvia, db_statement_io_mid_result_drop_idle_close_and_error_redaction) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;

    // 1. Mid-result drop fails query/execute/stream as io_error on both drivers; idle close reconnects cleanly.
    for (const auto driver : database_drivers) {
        for (int kind : {0, 1, 2}) {
            std::optional<std::error_code> code;
            test::with_connected_db_client(driver, [kind, &code](db_client& c) -> task<void> {
                auto exec = c.executor();
                try {
                    if (kind == 0) {
                        (void)co_await exec.query("SELECT v");
                    } else if (kind == 1) {
                        (void)co_await exec.execute("SELECT v");
                    } else {
                        auto s = co_await exec.query_stream("SELECT v");
                        while (co_await s.read()) {
                        }
                    }
                } catch (const db_error& e) {
                    code = e.code();
                }
            }, peer_type::after_startup::drop_mid_result);
            EXPECT_TRUE(code == backend_error_code::io_error);
        }

        const auto check_idle = [driver](peer_type& peer) {
            std::string before, after;
            test::run_db_client(peer.config(driver), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
                auto exec = c.executor().with_options({.timeout_ = 5s});
                const auto r1 = co_await exec.query("SELECT v FROM before");
                before = r1.front().at("v").as<std::string_view>().value_or("");
                peer.wait_for_idle_close();
                (void)co_await sleep_for(c.worker(), 50ms);
                const auto r2 = co_await exec.query("SELECT v FROM after");
                after = r2.front().at("v").as<std::string_view>().value_or("");
            });
            EXPECT_TRUE(before == "before" && after == "after" && peer.startups() == 2U);
        };
        if (driver == db_driver::postgresql) {
#ifdef RUVIA_ENABLE_POSTGRESQL
            peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, {{.rows_ = {"before"}, .close_after_ = true}, {.rows_ = {"after"}}});
            check_idle(peer);
#endif
        } else {
#ifdef RUVIA_ENABLE_MARIADB
            peer_type peer(std::vector<peer_type::maria_reply>({{.rows_ = {"before"}, .close_after_ = true}, {.rows_ = {"after"}}}), peer_type::after_startup::reaccept);
            check_idle(peer);
#endif
        }
    }

#ifdef RUVIA_ENABLE_POSTGRESQL
    // 2. PG rejected statement redacts server text, keeps pooled connection, rolls back failed tx on kept slot, closes on COPY.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.error_ = "duplicate key for secret@example.com", .sql_state_ = "23505"}, {.rows_ = {"kept"}}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.status_ = 'E', .error_ = "syntax error"}, {.column_ = "", .command_ = "ROLLBACK"}, {.rows_ = {"after"}}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [](db_client& c) -> task<void> {
            auto exec = c.executor();
            try {
                (void)co_await exec.execute("INSERT INTO users (email) VALUES ($1)", std::string("secret@example.com"));
                ADD_FAILURE();
            } catch (const db_error& e) {
                const std::string msg = e.what();
                EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.sqlstate() == "23505" && msg.find("[sqlstate=23505]") != std::string::npos && msg.find("secret@example.com") == std::string::npos && msg.find("duplicate key") == std::string::npos);
            }
            const auto kept = co_await exec.query("SELECT v FROM records");
            EXPECT_EQ(kept.front().at("v").as<std::string_view>(), "kept");
            co_await exec.in_transaction([](db_transaction& tx) -> task<void> {
                EXPECT_THROW((void)co_await tx.query("SELEC v"), db_error);
                EXPECT_FALSE(tx.active());
            });
            const auto after = co_await exec.query("SELECT v FROM records");
            EXPECT_EQ(after.front().at("v").as<std::string_view>(), "after");
        });
        const auto parses = peer.postgres_parses();
        EXPECT_TRUE(parses.size() == 6U && parses[4].sql_ == "ROLLBACK" && peer.startups() == 1U);
    }
    for (const auto dir : {peer_type::postgres_copy_direction::input, peer_type::postgres_copy_direction::output}) {
        for (const bool is_query : {true, false}) {
            peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, {{.copy_ = dir}, {.rows_ = {"fresh"}}});
            test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [dir, is_query](db_client& c) -> task<void> {
                const auto* sql = dir == peer_type::postgres_copy_direction::input ? "COPY records FROM STDIN" : "COPY records TO STDOUT";
                try {
                    if (is_query) {
                        (void)co_await c.executor().query(sql);
                    } else {
                        (void)co_await c.executor().execute(sql);
                    }
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.code(), backend_error_code::protocol_error);
                }
                const auto fresh = co_await c.executor().query("SELECT v FROM records");
                EXPECT_EQ(fresh.front().at("v").as<std::string_view>(), "fresh");
            });
            EXPECT_TRUE(peer.startups() == 2U && peer.postgres_parses().size() == 2U);
        }
    }
#endif

#ifdef RUVIA_ENABLE_MARIADB
    // 3. MariaDB text and prepared protocol both redact server error text.
    {
        const peer_type::maria_reply dup{.column_ = "", .error_ = "Duplicate entry 'secret@example.com' for key 'email'", .code_ = 1062, .sql_state_ = "23000"};
        peer_type peer(std::vector<peer_type::maria_reply>{dup, dup}, peer_type::after_startup::idle);
        test::run_db_client(peer.config(db_driver::mariadb), {.queue_capacity_ = 8}, [](db_client& c) -> task<void> {
            auto exec = c.executor();
            for (const bool prepared : {false, true}) {
                try {
                    if (prepared) {
                        (void)co_await exec.execute("INSERT INTO users (email) VALUES (?)", std::string("secret@example.com"));
                    } else {
                        (void)co_await exec.execute("INSERT INTO users (email) VALUES ('secret@example.com')");
                    }
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    const std::string msg = e.what();
                    EXPECT_TRUE(e.vendor_code() == 1062 && e.sqlstate() == "23000" && msg.find("[errno=1062] [sqlstate=23000]") != std::string::npos && msg.find("secret@example.com") == std::string::npos && msg.find("Duplicate entry") == std::string::npos);
                }
            }
        });
    }
#endif
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_postgresql_prepared_cache_reuse_and_stale_revalidation) {
    using peer_type = test::backend_startup_peer;
    constexpr std::string_view sql = "SELECT v FROM records WHERE id = $1";
    const auto first_val = [sql](db_executor& ex, auto param) -> task<std::string> {
        const db_rows rows = co_await ex.query(sql, param);
        co_return std::string(rows.front().at("v").as<std::string_view>().value_or(""));
    };

    // 1. Repeated SQL parsed unnamed -> named -> bound by name; different param type gets distinct entry.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.rows_ = {"c"}}, {.rows_ = {"d"}}, {.rows_ = {"e"}}, {.rows_ = {"f"}}});
        std::vector<std::string> vals;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            auto ex = c.executor();
            for (const std::int64_t id : {1, 2, 3}) {
                vals.push_back(co_await first_val(ex, id));
            }
            for (const double id : {1.5, 2.5, 3.5}) {
                vals.push_back(co_await first_val(ex, id));
            }
        });
        EXPECT_EQ(vals, (std::vector<std::string>{"a", "b", "c", "d", "e", "f"}));
        const auto stmts = peer.postgres_parses();
        ASSERT_EQ(stmts.size(), 4U);
        EXPECT_TRUE(stmts[0].parameter_types_ == std::vector<std::uint32_t>{20} && stmts[1].parameter_values_.size() == 2U && stmts[2].parameter_types_ == std::vector<std::uint32_t>{701} && stmts[3].parameter_values_.size() == 2U);
    }

    // 2. Outside tx: 0A000/RevalidateCachedQuery and 26000/FetchPreparedStatement auto-retry; ExecInitNode 0A000 does NOT retry.
    for (const auto& [st, routine, should_retry] : std::array{std::tuple{"0A000", "RevalidateCachedQuery", true}, std::tuple{"26000", "FetchPreparedStatement", true}, std::tuple{"0A000", "ExecInitNode", false}}) {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.error_ = "err", .sql_state_ = st, .routine_ = routine}, {.rows_ = {"c"}}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            auto ex = c.executor();
            EXPECT_EQ(co_await first_val(ex, std::int64_t{1}), "a");
            EXPECT_EQ(co_await first_val(ex, std::int64_t{1}), "b");
            if (should_retry) {
                EXPECT_EQ(co_await first_val(ex, std::int64_t{1}), "c");
            } else {
                EXPECT_THROW((void)co_await first_val(ex, std::int64_t{1}), db_error);
                EXPECT_EQ(co_await first_val(ex, std::int64_t{1}), "c");
            }
        });
        EXPECT_TRUE(peer.postgres_parses().size() == 3U && peer.startups() == 1U);
    }

    // 3. Inside tx: stale plan aborts tx, rolls back, and re-parses on next pooled query.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.rows_ = {"a"}, .status_ = 'T'}, {.rows_ = {"b"}, .status_ = 'T'}, {.status_ = 'E', .error_ = "stale", .sql_state_ = "0A000", .routine_ = "RevalidateCachedQuery"}, {.column_ = "", .command_ = "ROLLBACK"}, {.rows_ = {"c"}}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& c) -> task<void> {
            auto ex = c.executor();
            co_await ex.in_transaction([sql](db_transaction& tx) -> task<void> {
                (void)co_await tx.query(sql, std::int64_t{1});
                (void)co_await tx.query(sql, std::int64_t{1});
                try {
                    (void)co_await tx.query(sql, std::int64_t{1});
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_EQ(e.sqlstate(), "0A000");
                    EXPECT_EQ(e.kind(), db_error_kind::other);
                }
                EXPECT_FALSE(tx.active());
            });
            EXPECT_EQ(co_await first_val(ex, std::int64_t{1}), "c");
        });
        const auto stmts = peer.postgres_parses();
        EXPECT_TRUE(stmts.size() == 5U && stmts[3].sql_ == "ROLLBACK" && stmts[4].sql_ == sql);
    }
}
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
        deadline_.async_wait([this](const std::error_code& ec) {
            if (!ec) {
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
        std::error_code ec;
        acceptor_.close(ec);
        stream_.next_layer().close(ec);
        deadline_.cancel();
    }
    asio::awaitable<void> serve() {
        struct cleanup {
            handshake_peer& p_;
            ~cleanup() {
                p_.close();
            }
        } guard{*this};
        co_await acceptor_.async_accept(stream_.next_layer(), asio::use_awaitable);
        if (maria_) {
            std::string g(1, '\x0a');
            g.append("8.0.0-test", 11);
            g.append("\x01\0\0\0", 4);
            g.append("12345678\0", 9);
            g.append("\x05\xaa\x2d\x02\0\x0a\0\x15", 8);
            g.append(10, '\0');
            g.append("abcdefghijkl\0", 13);
            g.append("mysql_native_password", 22);
            std::string pkt(1, static_cast<char>(g.size()));
            pkt.append(3, '\0');
            pkt.append(g);
            co_await asio::async_write(stream_.next_layer(), asio::buffer(pkt), asio::use_awaitable);
            std::array<unsigned char, 4> hdr{};
            co_await asio::async_read(stream_.next_layer(), asio::buffer(hdr), asio::use_awaitable);
            const auto sz = std::size_t{hdr[0]} | (std::size_t{hdr[1]} << 8) | (std::size_t{hdr[2]} << 16);
            if (sz != 32) {
                throw std::runtime_error("expected MariaDB SSLRequest");
            }
            std::vector<unsigned char> req(sz);
            co_await asio::async_read(stream_.next_layer(), asio::buffer(req), asio::use_awaitable);
        } else {
            std::array<unsigned char, 8> req{};
            co_await asio::async_read(stream_.next_layer(), asio::buffer(req), asio::use_awaitable);
            if (req != std::array<unsigned char, 8>{0, 0, 0, 8, 4, 210, 22, 47}) {
                throw std::runtime_error("expected PostgreSQL SSLRequest");
            }
            co_await asio::async_write(stream_.next_layer(), asio::buffer("S", 1), asio::use_awaitable);
        }
        std::error_code ec;
        co_await stream_.async_handshake(asio::ssl::stream_base::server, asio::redirect_error(asio::use_awaitable, ec));
        if (!ec) {
            // Even a partial startup header is application data. Do not wait
            // for a complete header and turn a subsequent disconnect into zero.
            std::array<char, 4> len{};
            const auto n = co_await stream_.async_read_some(asio::buffer(len), asio::redirect_error(asio::use_awaitable, ec));
            received_ = n != 0;
        }
        // Negative cases intentionally reject the TLS handshake or close
        // before startup. A fixture deadline or unrelated I/O error must fail.
        if (ec && !ruvia::test::backend_peer_disconnected(ec, false) && ec != asio::ssl::error::stream_truncated && ec.category() != asio::error::get_ssl_category()) {
            throw std::system_error(ec, "receiving database TLS startup");
        }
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

bool sends_startup(db_driver driver, const char* ref, const char* cn, const char* san, std::uint64_t rec_lim = std::uint64_t{1} << 23, int ver = 0, bool ec_key = false, bool mtls = false, const char* cipher = nullptr, tls_version min_v = tls_version::tls_1_2) {
    test::tls_identity id(cn, san, ec_key);
    auto* ctx = id.context_.native_handle();
    if (ver != 0) {
        SSL_CTX_set_security_level(ctx, 0);
        if (SSL_CTX_set_min_proto_version(ctx, ver) != 1 || SSL_CTX_set_max_proto_version(ctx, ver) != 1) {
            throw std::runtime_error("cannot pin peer TLS version");
        }
    }
    if (cipher != nullptr && SSL_CTX_set_cipher_list(ctx, cipher) != 1) {
        throw std::runtime_error("cannot pin peer cipher");
    }
    if (mtls) {
        if (SSL_CTX_load_verify_locations(ctx, id.ca_file_.string().c_str(), nullptr) != 1) {
            throw std::runtime_error("cannot trust peer client cert");
        }
        SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER | SSL_VERIFY_FAIL_IF_NO_PEER_CERT, nullptr);
    }
    handshake_peer peer(id.context_, driver == db_driver::mariadb);
    db_config cfg{.driver_ = driver, .host_ = "127.0.0.1", .port_ = peer.port(), .username_ = "test", .database_ = "test"};
    cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_};
    cfg.tls_.options_.minimum_version_ = min_v;
    cfg.tls_.options_.max_outgoing_records_ = rec_lim;
    cfg.connect_timeout_ = std::chrono::seconds(3);
    if (mtls) {
        std::filesystem::permissions(id.private_key_file(), std::filesystem::perms::owner_read | std::filesystem::perms::owner_write);
        cfg.tls_.options_.identity_ = {.source_ = ruvia::tls_identity_files{.certificate_chain_file_ = id.ca_file_, .private_key_file_ = id.private_key_file()}};
    }
    if (driver == db_driver::postgresql) {
        cfg.tls_.options_.server_name_ = ref;
    }
    bool failed = false;
    try {
        (void)db_migrator::run(cfg, {});
    } catch (const db_error& e) {
        failed = e.code() == backend_error_code::connect_failed;
    }
    if (!failed) {
        throw std::runtime_error("peer must end startup");
    }
    return peer.received_application_data();
}
}  // namespace database_tls_tests

TEST(Ruvia, db_tls_san_identity_protocol_floor_mtls_ciphers_and_record_limits) {
    using database_tls_tests::sends_startup;
    constexpr auto lim = std::uint64_t{1} << 23;
    for (const auto driver : database_drivers) {
        // 1. Strict SAN verification (CN ignored, IP/DNS type mismatch rejected, record limit enforced).
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "127.0.0.1", ""));
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "DNS:127.0.0.1"));
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.2"));
        EXPECT_TRUE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1"));
        EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", 1));
        if (driver == db_driver::postgresql) {
            EXPECT_FALSE(sends_startup(driver, "audit.test", "audit.test", ""));
            EXPECT_FALSE(sends_startup(driver, "audit.test", "audit.test", "DNS:other.test"));
            EXPECT_TRUE(sends_startup(driver, "audit.test", "other.test", "DNS:audit.test"));
            EXPECT_TRUE(sends_startup(driver, "AUDIT.test.", "other.test", "DNS:audit.test"));
            EXPECT_FALSE(sends_startup(driver, "audit.test", "other.test", "DNS:audit.test", 1));
        }

        // 2. RSA & ECDSA: TLS 1.2 + mTLS allowed; TLS 1.0/1.1 & CBC ciphers rejected; configured min TLS 1.2/1.3 enforced.
        for (const bool ec : {false, true}) {
            EXPECT_TRUE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", lim, TLS1_2_VERSION, ec));
            EXPECT_TRUE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", lim, TLS1_2_VERSION, ec, true));
            EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", lim, TLS1_VERSION, ec));
            EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", lim, TLS1_1_VERSION, ec));
            EXPECT_FALSE(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", lim, TLS1_2_VERSION, ec, false, ec ? "ECDHE-ECDSA-AES128-SHA" : "ECDHE-RSA-AES128-SHA"));
        }
        for (const auto min_v : {tls_version::tls_1_2, tls_version::tls_1_3}) {
            for (const int ver : {TLS1_2_VERSION, TLS1_3_VERSION}) {
                EXPECT_EQ(sends_startup(driver, "127.0.0.1", "other.test", "IP:127.0.0.1", lim, ver, false, false, nullptr, min_v), ver >= static_cast<int>(min_v));
            }
        }
    }
}

namespace {
void check_unverifiable_history(test::backend_startup_peer& peer, db_driver driver, std::span<const db_migration> migs) {
    auto cfg = peer.config(driver);
    cfg.username_ = "test";
    cfg.command_timeout_ = std::chrono::seconds(2);
    try {
        (void)db_migrator::run(cfg, migs);
        ADD_FAILURE();
    } catch (const db_error&) {
        throw;
    } catch (const std::runtime_error&) {
    }
}

template <typename pred_type>
std::optional<std::error_code> interrupted_migration(const db_config& cfg, operation_options op, stop_source* stop, pred_type lock_seen) {
    const std::array migs{db_migration{{.id_ = "001", .sql_ = "CREATE TABLE t(id INT)"}}};
    worker_pool loops({.worker_count_ = 1});
    const db_migrator m(loops.worker(0), cfg);
    auto task_run = m.migrate(migs, std::move(op));
    loops.start();
    auto fut = loops.worker(0).submit(std::move(task_run)).take_value();
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!lock_seen() && std::chrono::steady_clock::now() < until) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(lock_seen());
    if (stop != nullptr) {
        stop->request_stop();
    }
    EXPECT_TRUE(fut.wait_for(std::chrono::seconds(5)));
    loops.join();
    try {
        (void)std::move(fut).take_value();
    } catch (const db_error& e) {
        return e.code();
    }
    return std::nullopt;
}
}  // namespace

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_migrator_postgresql_history_lock_loss_order_dns_and_cancellation) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    const std::array single{db_migration{{.id_ = "001", .sql_ = "CREATE TABLE t(id INT)"}}};

    // 1. Unverifiable checksum (empty / NULL) & missing digest column rejected.
    for (const bool null : {false, true}) {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}}, {.column_ = "", .command_ = "RESET"}, {.column_ = "", .command_ = "CREATE TABLE"}, {.column_ = "?column?", .type_ = 23, .rows_ = {"1"}}, {.column_ = "checksum", .rows_ = {""}, .null_rows_ = {null}}, {.column_ = "", .command_ = "UPDATE 1"}, {.column_ = "pg_advisory_unlock", .type_ = 16, .rows_ = {"t"}}});
        check_unverifiable_history(peer, db_driver::postgresql, single);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}}, {.column_ = "", .command_ = "RESET"}, {.column_ = "", .command_ = "CREATE TABLE"}, {.column_ = "?column?", .type_ = 23}, {.column_ = "", .command_ = "ALTER TABLE"}, {.column_ = "pg_advisory_unlock", .type_ = 16, .rows_ = {"t"}}});
        check_unverifiable_history(peer, db_driver::postgresql, {});
    }

    {
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{{{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}, .null_rows_ = {true}}}});
        auto cfg = peer.config();
        cfg.username_ = "test";
        cfg.command_timeout_ = 2s;
        try {
            (void)db_migrator::run(cfg, single);
            FAIL() << "migration proceeded without a lock acknowledgement";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::protocol_error);
        }
        peer.wait_for_disconnects();
    }

    // 2. Locked session lost after unwrapped BEGIN -> fails io_error without opening replacement session.
    {
        const std::array unwrapped{db_migration{{.id_ = "001", .sql_ = "BEGIN", .atomicity_ = db_migration_atomicity::unwrapped}}};
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{
            {{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}}, {.column_ = "", .command_ = "RESET"}, {.column_ = "", .command_ = "CREATE TABLE"}, {.column_ = "?column?", .type_ = 23, .rows_ = {"1"}}, {.column_ = "checksum"}, {.column_ = "count", .type_ = 20, .rows_ = {"0"}}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}},
            {{.column_ = "", .command_ = "INSERT 0 1"}, {.column_ = "pg_advisory_unlock", .type_ = 16, .rows_ = {"t"}}},
        });
        auto cfg = peer.config();
        cfg.username_ = "test";
        cfg.command_timeout_ = 2s;
        try {
            (void)db_migrator::run(cfg, unwrapped);
            ADD_FAILURE();
        } catch (const db_error& e) {
            EXPECT_EQ(e.code(), backend_error_code::io_error);
        }
        EXPECT_EQ(peer.startups(), 1U);
    }

    // 3. Out-of-order history rejected before running earlier pending DDL; unresolvable DNS fails as db_error.
    {
        const std::array ordered{db_migration{{.id_ = "001", .sql_ = "CREATE TABLE t1(id INT)", .atomicity_ = db_migration_atomicity::unwrapped}}, db_migration{{.id_ = "002", .sql_ = "CREATE TABLE t2(id INT)", .atomicity_ = db_migration_atomicity::unwrapped}}};
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{{{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}}, {.column_ = "", .command_ = "RESET"}, {.column_ = "", .command_ = "CREATE TABLE"}, {.column_ = "?column?", .type_ = 23, .rows_ = {"1"}}, {.column_ = "checksum"}, {.column_ = "checksum", .rows_ = {"digest"}}, {.column_ = "pg_advisory_unlock", .type_ = 16, .rows_ = {"t"}}}});
        auto cfg = peer.config();
        cfg.username_ = "test";
        EXPECT_THROW((void)db_migrator::run(cfg, ordered), std::runtime_error);
        for (const auto& p : peer.postgres_parses()) {
            EXPECT_EQ(p.sql_.find("CREATE TABLE t1"), std::string::npos);
        }
        EXPECT_THROW((void)db_migrator::run({.driver_ = db_driver::postgresql, .host_ = "ruvia-migrator.invalid", .tls_ = {.mode_ = client_tls_mode::disabled}, .connect_timeout_ = 1s}, {}), db_error);
    }

    // 4. Held advisory lock ends cleanly on cancellation and timeout.
    for (const bool cancel : {true, false}) {
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{{{.column_ = "", .command_ = "SET"}, {.column_ = "pg_advisory_lock", .rows_ = {""}, .hold_ = 1}}});
        auto cfg = peer.config();
        cfg.username_ = "test";
        stop_source stop;
        const auto seen = [&] {
            return std::ranges::any_of(peer.postgres_parses(), [](const auto& p) {
                return p.sql_.find("pg_advisory_lock") != std::string::npos;
            });
        };
        const auto code = cancel ? interrupted_migration(cfg, {.stop_token_ = stop.token()}, &stop, seen) : interrupted_migration(cfg, {.timeout_ = 200ms}, nullptr, seen);
        EXPECT_TRUE(code == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
        peer.release_hold(1);
        peer.wait_for_disconnects();
    }
}
#endif

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_migrator_mariadb_history_and_lock_cancellation) {
    using namespace std::chrono_literals;
    using peer_type = test::backend_startup_peer;
    const std::array single{db_migration{{.id_ = "001", .sql_ = "CREATE TABLE t(id INT)"}}};
    for (const bool null : {false, true}) {
        peer_type peer(std::vector<peer_type::maria_reply>{{.column_ = ""}, {.rows_ = {"0"}, .null_rows_ = {null}}}, peer_type::after_startup::idle);
        auto cfg = peer.config(db_driver::mariadb);
        cfg.username_ = "test";
        cfg.command_timeout_ = 2s;
        try {
            (void)db_migrator::run(cfg, single);
            FAIL() << "migration proceeded without acquiring the lock";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::command_failed);
            EXPECT_EQ(error.kind(), null ? db_error_kind::other : db_error_kind::lock_timeout);
        }
        peer.wait_for_disconnects();
    }
    for (const bool null : {false, true}) {
        peer_type peer(std::vector<peer_type::maria_reply>{{.column_ = ""}, {.rows_ = {"1"}}, {.column_ = ""}, {.rows_ = {"1"}}, {.column_ = "checksum", .rows_ = {""}, .null_rows_ = {null}}, {.column_ = "", .affected_rows_ = 1}, {.column_ = ""}}, peer_type::after_startup::idle);
        check_unverifiable_history(peer, db_driver::mariadb, single);
    }
    {
        peer_type peer(std::vector<peer_type::maria_reply>{{.column_ = ""}, {.rows_ = {"1"}}, {.column_ = ""}, {}, {.column_ = ""}, {.column_ = ""}}, peer_type::after_startup::idle);
        check_unverifiable_history(peer, db_driver::mariadb, {});
    }
    for (const bool cancel : {true, false}) {
        peer_type peer(std::vector<peer_type::maria_reply>{{.column_ = ""}, {.rows_ = {"1"}, .hold_ = 1}}, peer_type::after_startup::idle);
        auto cfg = peer.config(db_driver::mariadb);
        cfg.username_ = "test";
        stop_source stop;
        const auto seen = [&] {
            return std::ranges::any_of(peer.maria_commands(), [](const auto& c) {
                return c.find("GET_LOCK") != std::string::npos;
            });
        };
        const auto code = cancel ? interrupted_migration(cfg, {.stop_token_ = stop.token()}, &stop, seen) : interrupted_migration(cfg, {.timeout_ = 200ms}, nullptr, seen);
        EXPECT_TRUE(code == (cancel ? backend_error_code::cancelled : backend_error_code::timeout));
        peer.release_hold(1);
        peer.wait_for_disconnects();
    }
}
#endif
