#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/post.hpp>
#include <gtest/gtest.h>

#include "db_pipeline_harness.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_client.h"
#include "ruvia/db_pipeline.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "worker_task_fixture.h"

namespace {
using namespace ruvia;
using namespace std::chrono_literals;
using pipeline_test::peer_type;

[[nodiscard]] std::vector<std::string> parsed_sql(peer_type& peer) {
    std::vector<std::string> sql;
    for (const auto& p : peer.postgres_parses()) {
        sql.push_back(p.sql_);
    }
    return sql;
}
}  // namespace

TEST(Ruvia, db_transaction_pipeline_follows_moves_and_rejects_expired_flushes) {
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.rows_ = {"inside"}, .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
    test::run_db_client(peer.config(), {}, [](db_client& connected) -> task<void> {
        std::optional<db_pipeline> pipe;
        std::optional<task<std::vector<db_pipeline_result>>> pending;
        co_await connected.executor().with_options({.timeout_ = 5s}).in_transaction([&](db_transaction& orig) -> task<void> {
            const auto view = orig.with_options({.timeout_ = 5s});
            auto moved = std::move(orig);
            pipe.emplace(view.pipeline());
            pipe->query("SELECT 'inside'");
            auto owner = std::move(moved);
            const auto res = co_await pipe->flush();
            EXPECT_EQ(res.at(0).rows().front()[0].as<std::string_view>(), "inside");
            pending.emplace(pipe->query("SELECT 'must not run'").flush());
            co_await owner.commit();
            EXPECT_THROW((void)view.pipeline(), std::logic_error);
            EXPECT_THROW((void)co_await pipe->flush(), std::logic_error);
        });
        EXPECT_THROW((void)co_await std::move(*pending), std::logic_error);
        EXPECT_THROW((void)co_await pipe->query("SELECT 'not pooled'").flush(), std::logic_error);
    });
}

TEST(Ruvia, db_postgresql_raw_parameter_limit_rejects_oversized_batches_before_execution) {
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"ok"}}});
    test::run_db_client(peer.config(), {}, [](db_client& connected) -> task<void> {
        const auto ex = connected.executor().with_options({.timeout_ = 5s});
        const std::vector<db_value> params(65536, db_value(nullptr));
        const std::span<const db_value> bindings(params);
        EXPECT_THROW((void)co_await ex.query("SELECT $1", bindings), std::invalid_argument);
        EXPECT_THROW((void)co_await ex.pipeline().query("SELECT 'prefix'").query("SELECT $1", bindings).flush(), std::invalid_argument);
        const auto rows = co_await ex.query("SELECT 'ok'");
        EXPECT_EQ(rows.front()[0].as<std::string_view>(), "ok");
    });
    EXPECT_EQ(parsed_sql(peer), (std::vector<std::string>{"SELECT 'ok'"}));
}

TEST(Ruvia, db_postgresql_numeric_bind_preserves_scale_and_group_weights) {
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"ok"}}});
    test::run_db_client(peer.config(), {}, [](db_client& connected) -> task<void> {
        (void)co_await connected.executor().query("SELECT $1::numeric + $2 + $3 + $4 AS v",
            decimal("0.00"), decimal("-0.00001230"), decimal("10000.0000"), decimal("1.000000000000000000000000001"));
    });
    const auto parses = peer.postgres_parses();
    ASSERT_EQ(parses.size(), 1U);
    EXPECT_EQ(parses[0].parameter_types_, (std::vector<std::uint32_t>{1700, 1700, 1700, 1700}));
    EXPECT_EQ(parses[0].parameter_values_, (std::vector<std::optional<std::string>>{
                                               std::string("\0\0\0\0\0\0\0\2", 8),
                                               std::string("\0\1\xff\xfe\x40\0\0\x08\4\xce", 10),
                                               std::string("\0\1\0\1\0\0\0\4\0\1", 10),
                                               std::string("\0\x08\0\0\0\0\0\x1b\0\1\0\0\0\0\0\0\0\0\0\0\0\0\0\x0a", 24),
                                           }));
}

TEST(Ruvia, db_postgresql_stream_lifecycle_utc_params_and_rejected_streams) {
    // 1. Exhausted stream (populated & empty) preserves column_names, buffered results, connection, and allows concurrent pipeline reuse.
    for (const bool empty : {false, true}) {
        std::vector<peer_type::postgres_reply> replies;
        for (int i = 0; i < 3; ++i) {
            replies.push_back({.rows_ = empty ? std::vector<std::string>{} : std::vector<std::string>{"stream-a", "stream-b"}, .command_ = empty ? "SELECT 0" : "SELECT 2"});
            replies.push_back({.rows_ = {"buffered-a", "buffered-b"}, .command_ = "SELECT 2"});
        }
        replies.push_back({.rows_ = {"first"}, .batch_ = 3});
        replies.push_back({.rows_ = {"second"}});
        replies.push_back({.column_ = "", .command_ = "UPDATE 2"});
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        std::array<pipeline_test::outcome, 3> pipe_out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            for (int i = 0; i < 3; ++i) {
                auto s = co_await ex.query_stream("SELECT v FROM streamed WHERE id > $1", i);
                const auto names = s.column_names();
                EXPECT_TRUE(names.size() == 1U && names.front() == "v");
                std::vector<std::string> vals;
                while (auto row = co_await s.read()) {
                    vals.emplace_back(row->at("v").as<std::string_view>().value_or(""));
                }
                EXPECT_EQ(vals, empty ? std::vector<std::string>{} : std::vector<std::string>({"stream-a", "stream-b"}));
                EXPECT_TRUE(!s.active() && s.column_names().data() == names.data());
                co_await s.close();
                EXPECT_EQ(s.column_names().data(), names.data());
                const auto rows = co_await ex.query("SELECT v FROM buffered WHERE id > $1", i);
                EXPECT_TRUE(rows.size() == 2U && rows[0].at("v").as<std::string_view>() == "buffered-a" && rows[1].at("v").as<std::string_view>() == "buffered-b");
            }
            task_group g(connected.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM first", pipe_out[0]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM second", pipe_out[1]));
            g.spawn(pipeline_test::execute(ex, "UPDATE records SET v = 'done'", pipe_out[2]));
            co_await g.join();
        });
        EXPECT_TRUE(pipe_out[0].value_ == "first" && pipe_out[1].value_ == "second" && pipe_out[2].affected_rows_ == 2U && peer.startups() == 1U);
    }

    // 2. UTC parameters preserve offset across buffered & streamed queries (untyped OID 0, ISO UTC text).
    {
        const utc_microseconds ts = utc_seconds(std::chrono::sys_days(std::chrono::year{2024} / 2 / 29)) + 123456us;
        const db_value param(ts);
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"2024-02-29 05:00:00.123456+05"}}, {.rows_ = {"2024-02-29 05:30:00.123456+05:30"}}, {.rows_ = {"2024-02-29 00:09:21.123456+00:09:21"}}, {.rows_ = {"2024-02-28 20:29:08.123456-03:30:52"}}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            for (int i = 0; i < 3; ++i) {
                const auto rows = co_await ex.query("SELECT $1::timestamptz AS v", param);
                EXPECT_TRUE(!rows.empty() && rows[0].at("v").as<utc_microseconds>() == ts);
            }
            auto s = co_await ex.query_stream("SELECT $1::timestamptz AS v", param);
            const auto row = co_await s.read();
            EXPECT_TRUE(row && row->at("v").as<utc_microseconds>() == ts && !(co_await s.read()));
        });
        std::vector<std::optional<std::string>> bound;
        for (const auto& p : peer.postgres_parses()) {
            EXPECT_EQ(p.parameter_types_, std::vector<std::uint32_t>{0});
            bound.insert(bound.end(), p.parameter_values_.begin(), p.parameter_values_.end());
        }
        EXPECT_EQ(bound, std::vector<std::optional<std::string>>(4, "2024-02-29T00:00:00.123456Z"));
    }

    // 3. Rejected stream transaction (BEGIN READ ONLY) retires connection; rejected idle non-row stream (UPDATE) keeps cached connection.
    constexpr std::string_view cached_sql = "SELECT v FROM records WHERE id > $1";
    for (const bool next_tx : {false, true}) {
        std::vector<peer_type::postgres_reply> orig{{.rows_ = {"off"}}, {.rows_ = {"off"}}, {.column_ = "", .command_ = "BEGIN", .status_ = 'T'}};
        std::vector<peer_type::postgres_reply> repl;
        if (next_tx) {
            orig.push_back({.column_ = "", .command_ = "BEGIN", .status_ = 'T'});
            repl.push_back({.column_ = "", .command_ = "BEGIN", .status_ = 'T'});
        }
        orig.push_back({.rows_ = {"on"}, .status_ = 'T'});
        repl.push_back({.rows_ = {"off"}, .status_ = next_tx ? 'T' : 'I'});
        if (next_tx) {
            orig.push_back({.column_ = "", .command_ = "COMMIT"});
            repl.push_back({.column_ = "", .command_ = "COMMIT"});
        }
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{std::move(orig), std::move(repl)});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [next_tx, cached_sql](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            for (int i = 0; i < 2; ++i) {
                const auto r = co_await ex.query(cached_sql, 1);
                EXPECT_EQ(r.front().at("v").as<std::string_view>(), "off");
            }
            EXPECT_THROW((void)co_await ex.query_stream("BEGIN READ ONLY"), std::invalid_argument);
            if (next_tx) {
                co_await ex.in_transaction([cached_sql](db_transaction& tx) -> task<void> {
                    const auto r = co_await tx.query(cached_sql, 1);
                    EXPECT_EQ(r.front().at("v").as<std::string_view>(), "off");
                    co_await tx.commit();
                });
            } else {
                const auto r = co_await ex.query(cached_sql, 1);
                EXPECT_EQ(r.front().at("v").as<std::string_view>(), "off");
            }
        });
        EXPECT_EQ(peer.startups(), 2U);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"before"}}, {.rows_ = {"prepared"}}, {.column_ = "", .command_ = "UPDATE 1"}, {.rows_ = {"after-a", "after-b"}, .command_ = "SELECT 2"}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [cached_sql](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            for (int i = 0; i < 2; ++i) {
                EXPECT_EQ((co_await ex.query(cached_sql, i)).size(), 1U);
            }
            EXPECT_THROW((void)co_await ex.query_stream("UPDATE records SET v = 'changed'"), std::invalid_argument);
            const auto r = co_await ex.query(cached_sql, 0);
            EXPECT_TRUE(r.size() == 2U && r[0].at("v").as<std::string_view>() == "after-a" && r[1].at("v").as<std::string_view>() == "after-b");
        });
        EXPECT_EQ(peer.startups(), 1U);
        EXPECT_EQ(parsed_sql(peer), (std::vector<std::string>{std::string(cached_sql), std::string(cached_sql), "UPDATE records SET v = 'changed'"}));
    }

    // 4. Stream SQL errors (immediate, deferred Sync, drop-before-ReadyForQuery) and drain interruption precedence.
    for (const bool deferred : {false, true}) {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.rows_ = deferred ? std::vector<std::string>{"dup"} : std::vector<std::string>{}, .command_ = "INSERT 0 1", .error_ = "dup", .sql_state_ = "23505", .sync_fails_ = deferred}, {.rows_ = {"reused"}}});
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [deferred](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            if (deferred) {
                auto s = co_await ex.query_stream("INSERT INTO records (v) VALUES ('dup') RETURNING v");
                EXPECT_EQ((co_await s.read())->at("v").as<std::string_view>(), "dup");
                try {
                    (void)co_await s.read();
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.sqlstate() == "23505");
                }
                EXPECT_FALSE(s.active());
            } else {
                try {
                    (void)co_await ex.query_stream("INSERT INTO records (v) VALUES ('dup') RETURNING v");
                    ADD_FAILURE();
                } catch (const db_error& e) {
                    EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.sqlstate() == "23505");
                }
            }
            pipeline_test::outcome res;
            co_await pipeline_test::query(ex, "SELECT v FROM records", res);
            EXPECT_EQ(res.value_, "reused");
        });
        EXPECT_EQ(peer.startups(), 1U);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.error_ = "div0", .sql_state_ = "22012", .disconnect_before_ready_ = true}, {.rows_ = {"reconnected"}}});
        test::run_db_client(peer.config(), {}, [](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = 5s});
            try {
                (void)co_await db.query_stream("SELECT 1 / 0");
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_TRUE(e.code() == backend_error_code::command_failed && e.sqlstate() == "22012");
            }
            pipeline_test::outcome res;
            co_await pipeline_test::query(db, "SELECT v FROM records", res);
            EXPECT_EQ(res.value_, "reconnected");
        });
        EXPECT_EQ(peer.startups(), 2U);
    }
    for (const auto inter : {backend_error_code::cancelled, backend_error_code::timeout, backend_error_code::closing}) {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.error_ = "div0", .sql_state_ = "22012", .hold_ = 1, .ready_after_hold_ = true}, {.rows_ = {"reconnected"}}});
        decltype(auto) io = test::new_test_io_context();
        worker_attachment att(io);
        db_client client(att.worker(), peer.config());
        stop_source stop;
        test::drive_backend_client(att, client, [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = 5s});
            operation_options opts;
            if (inter == backend_error_code::cancelled) {
                opts.stop_token_ = stop.token();
                asio::post(io, [&stop] {
                    stop.request_stop();
                });
            } else if (inter == backend_error_code::closing) {
                asio::post(io, [&connected] {
                    connected.request_stop();
                });
            } else {
                opts.timeout_ = 20ms;
            }
            try {
                (void)co_await db.with_options(opts).query_stream("SELECT 1 / 0");
                ADD_FAILURE();
            } catch (const db_error& e) {
                EXPECT_EQ(e.code(), inter);
            }
            peer.release_hold(1);
            if (inter != backend_error_code::closing) {
                pipeline_test::outcome res;
                co_await pipeline_test::query(db, "SELECT v FROM records", res);
                EXPECT_EQ(res.value_, "reconnected");
            }
        });
        EXPECT_EQ(peer.startups(), inter == backend_error_code::closing ? 1U : 2U);
    }
}

TEST(Ruvia, db_postgresql_pipeline_concurrency_failures_depth_and_stale_retries) {
    // 1. Concurrent pipelining, isolated SQL error, and deferred Sync constraint failure on one connection.
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"a"}, .batch_ = 4}, {.rows_ = {"b"}}, {.column_ = "", .command_ = "UPDATE 3"}, {.rows_ = {"d"}}, {.rows_ = {"before"}, .batch_ = 4}, {.column_ = "", .command_ = "INSERT 0 1", .error_ = "dup", .sql_state_ = "23505", .sync_fails_ = true}, {.rows_ = {"dup"}, .command_ = "INSERT 0 1", .error_ = "dup", .sql_state_ = "23505", .sync_fails_ = true}, {.rows_ = {"after"}}, {.rows_ = {"reused"}}});
        std::array<pipeline_test::outcome, 4> b1;
        std::array<pipeline_test::outcome, 5> b2;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            task_group g1(connected.worker());
            g1.spawn(pipeline_test::query(ex, "SELECT v FROM a", b1[0]));
            g1.spawn(pipeline_test::query(ex, "SELECT v FROM b", b1[1]));
            g1.spawn(pipeline_test::execute(ex, "UPDATE c SET v = 1", b1[2]));
            g1.spawn(pipeline_test::query(ex, "SELECT v FROM d", b1[3]));
            co_await g1.join();

            task_group g2(connected.worker());
            g2.spawn(pipeline_test::query(ex, "SELECT v FROM r1", b2[0]));
            g2.spawn(pipeline_test::execute(ex, "INSERT INTO r VALUES ('dup')", b2[1]));
            g2.spawn(pipeline_test::query(ex, "INSERT INTO r VALUES ('dup') RETURNING v", b2[2]));
            g2.spawn(pipeline_test::query(ex, "SELECT v FROM r2", b2[3]));
            co_await g2.join();
            co_await pipeline_test::query(ex, "SELECT v FROM r3", b2[4]);
        });
        EXPECT_TRUE(b1[0].value_ == "a" && b1[1].value_ == "b" && b1[2].affected_rows_ == 3U && b1[3].value_ == "d");
        EXPECT_TRUE(b2[0].value_ == "before" && b2[1].error_ == backend_error_code::command_failed && b2[1].sql_state_ == "23505" && b2[2].error_ == backend_error_code::command_failed && b2[2].sql_state_ == "23505" && b2[3].value_ == "after" && b2[4].value_ == "reused");
        EXPECT_EQ(peer.startups(), 1U);
    }

    // 2. Lost connection (before/after first reply) & COPY protocol failure fail remaining in-flight statements and reconnect.
    for (const bool first_ok : {false, true}) {
        std::vector<peer_type::postgres_reply> replies;
        if (first_ok) {
            replies.push_back({.rows_ = {"a"}});
        }
        replies.push_back({.batch_ = first_ok ? 2U : 3U, .drop_ = true});
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        std::array<pipeline_test::outcome, 3> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            task_group g(connected.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::execute(ex, "UPDATE b SET v = 1", out[1]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            co_await g.join();
        });
        EXPECT_TRUE(first_ok ? (out[0].value_ == "a") : (out[0].error_ == backend_error_code::io_error));
        EXPECT_TRUE(out[1].error_ == backend_error_code::io_error && out[2].error_ == backend_error_code::io_error);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.rows_ = {"a"}, .batch_ = 3}, {.copy_ = peer_type::postgres_copy_direction::input}, {.rows_ = {"c"}}, {.rows_ = {"d"}}});
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            task_group g(connected.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::query(ex, "COPY records FROM STDIN", out[1]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            co_await g.join();
            co_await pipeline_test::query(ex, "SELECT v FROM d", out[3]);
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].error_ == backend_error_code::protocol_error && out[2].error_ == backend_error_code::protocol_error && out[3].value_ == "d" && peer.startups() == 2U);
    }

    // 3. Depth > pipeline limit preserves FIFO order; waiting beyond limit times out via acquire_timeout_; close & read_timeout fail all phases.
    {
        constexpr std::size_t n = 64;
        std::vector<peer_type::postgres_reply> replies;
        std::vector<std::string> sql;
        for (std::size_t i = 0; i < n; ++i) {
            replies.push_back({.rows_ = {std::to_string(i)}});
            sql.push_back("SELECT v FROM t" + std::to_string(i));
        }
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        std::vector<pipeline_test::outcome> out(n);
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            task_group g(connected.worker());
            for (std::size_t i = 0; i < n; ++i) {
                g.spawn(pipeline_test::query(ex, sql[i], out[i]));
            }
            co_await g.join();
        });
        for (std::size_t i = 0; i < n; ++i) {
            EXPECT_EQ(out[i].value_, std::to_string(i));
        }
        EXPECT_TRUE(parsed_sql(peer) == sql && peer.startups() == 1U);
    }
    {
        constexpr std::size_t n = 64;
        std::vector<peer_type::postgres_reply> replies;
        std::vector<std::string> sql;
        for (std::size_t i = 0; i < n; ++i) {
            replies.push_back({.rows_ = {std::to_string(i)}, .deferred_ = i == 0});
            sql.push_back("SELECT v FROM t" + std::to_string(i));
        }
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        auto cfg = peer.config();
        cfg.acquire_timeout_ = 100ms;
        std::vector<pipeline_test::outcome> out(n);
        test::run_db_client(cfg, {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor();
            task_group g(connected.worker());
            for (std::size_t i = 0; i < n; ++i) {
                g.spawn(pipeline_test::query(ex, sql[i], out[i]));
            }
            (void)co_await sleep_for(connected.worker(), 200ms);
            peer.release_replies();
            co_await g.join();
        });
        std::size_t done = 0;
        while (done < n && !out[done].error_) {
            EXPECT_EQ(out[done].value_, std::to_string(done));
            ++done;
        }
        EXPECT_TRUE(done > 0 && done < n && peer.postgres_parses().size() == done);
        for (std::size_t i = done; i < n; ++i) {
            EXPECT_TRUE(out[i].error_ == backend_error_code::timeout);
        }
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"x"}, .deferred_ = true}});
        std::vector<pipeline_test::outcome> out(40);
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor();
            task_group g(connected.worker());
            for (auto& o : out) {
                g.spawn(pipeline_test::query(ex, "SELECT v FROM t", o));
            }
            connected.request_stop();
            co_await g.join();
        });
        for (const auto& o : out) {
            EXPECT_TRUE(o.error_ == backend_error_code::cancelled || o.error_ == backend_error_code::closing);
        }
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.rows_ = {"a"}, .deferred_ = true, .batch_ = 3}, {.rows_ = {"b"}}, {.rows_ = {"c"}}, {.rows_ = {"d"}}});
        auto cfg = peer.config();
        cfg.read_timeout_ = 100ms;
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(cfg, {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor();
            task_group g(connected.worker());
            g.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
            g.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            co_await g.join();
            peer.release_replies();
            co_await pipeline_test::query(ex, "SELECT v FROM d", out[3]);
        });
        EXPECT_TRUE(out[0].error_ == backend_error_code::timeout && out[1].error_ == backend_error_code::timeout && out[2].error_ == backend_error_code::timeout && out[3].value_ == "d" && peer.startups() == 2U);
    }

    // 4. Stale cached statement (26000) & failed Parse (42P01) retry unnamed behind in-flight peers.
    constexpr std::string_view sql = "SELECT v FROM records WHERE id = $1";
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"a"}}, {.rows_ = {"b"}}, {.error_ = "missing", .sql_state_ = "26000", .routine_ = "FetchPreparedStatement", .batch_ = 2}, {.rows_ = {"d"}}, {.rows_ = {"e"}}});
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            co_await pipeline_test::query_id(ex, sql, 1, out[0]);
            co_await pipeline_test::query_id(ex, sql, 1, out[1]);
            task_group g(connected.worker());
            g.spawn(pipeline_test::query_id(ex, sql, 2, out[2]));
            g.spawn(pipeline_test::query_id(ex, sql, 3, out[3]));
            co_await g.join();
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].value_ == "b" && out[2].value_ == "e" && out[3].value_ == "d" && peer.postgres_parses().size() == 3U && peer.startups() == 1U);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"a"}}, {.error_ = "missing rel", .sql_state_ = "42P01", .batch_ = 2, .parse_fails_ = true}, {}, {.rows_ = {"c"}}});
        std::array<pipeline_test::outcome, 3> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            co_await pipeline_test::query_id(ex, sql, 1, out[0]);
            task_group g(connected.worker());
            g.spawn(pipeline_test::query_id(ex, sql, 2, out[1]));
            g.spawn(pipeline_test::query_id(ex, sql, 3, out[2]));
            co_await g.join();
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].error_ == backend_error_code::command_failed && out[1].sql_state_ == "42P01" && out[2].value_ == "c" && peer.postgres_parses().size() == 3U && peer.startups() == 1U);
    }
}

TEST(Ruvia, db_pool_release_skips_expired_transaction_without_bypassing_shared_query) {
    auto config = test::live_db_config("RUVIA_PG_TRANSACTION_PORT", db_driver::postgresql);
    if (!config) {
        GTEST_SKIP() << "Set RUVIA_PG_TRANSACTION_PORT to an isolated PostgreSQL instance";
    }
    test::run_db_client(*config, {}, [](db_client& client) -> task<void> {
        const auto ex = client.executor().with_options({.timeout_ = 5s});
        std::optional<db_stream_result> held(co_await ex.query_stream("SELECT generate_series(1, 2) AS v"));
        // Register the release first at the same absolute deadline. The
        // transaction is expired, but its timer hasn't dispatched yet.
        const auto deadline = std::chrono::steady_clock::now() + 50ms;
        worker_timer_registration release;
        EXPECT_TRUE(release.schedule(client.worker(), deadline, [&held](worker_timer_status status) noexcept {
            EXPECT_EQ(status, worker_timer_status::expired);
            held.reset();
        }));

        pipeline_test::outcome expired, shared;
        task_group queued(client.worker());
        queued.spawn(pipeline_test::begin_and_commit(ex.with_options({.timeout_ = operation_timeout(deadline)}), expired));
        queued.spawn(pipeline_test::query(ex, "SELECT set_config('ruvia.turn', 'shared', false) AS v", shared));
        queued.spawn(ex.in_transaction([](db_transaction& tx) -> task<void> {
            const auto rows = co_await tx.query("SELECT current_setting('ruvia.turn', true) AS v");
            EXPECT_EQ(rows.front().at("v").as<std::string_view>(), "shared");
            co_await tx.commit();
        }));
        co_await queued.join();
        EXPECT_EQ(expired.error_, backend_error_code::timeout);
        EXPECT_EQ(shared.value_, "shared");
    });
}

TEST(Ruvia, db_postgresql_pipeline_abandonment_and_transaction_scheduling) {
    // 1. Single abandoned statement (head or follower, cancel or timeout) leaves peers intact; all abandoned closes conn; new statement not queued behind abandoned head.
    for (const std::size_t idx : {std::size_t{0}, std::size_t{1}}) {
        for (const bool cancel : {true, false}) {
            peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
                {{.rows_ = {"a"}, .deferred_ = true, .batch_ = 3}, {.rows_ = {"b"}}, {.rows_ = {"c"}}, {.rows_ = {"d"}}});
            std::array<pipeline_test::outcome, 4> out;
            test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
                const auto ex = connected.executor();
                stop_source stop;
                const auto ab = cancel ? ex.with_options({.stop_token_ = stop.token()}) : ex.with_options({.timeout_ = 100ms});
                task_group others(connected.worker()), abandoned(connected.worker());
                const std::array<std::string_view, 3> qs{"SELECT v FROM a", "SELECT v FROM b", "SELECT v FROM c"};
                for (std::size_t i = 0; i < 3; ++i) {
                    (i == idx ? abandoned : others).spawn(pipeline_test::query(i == idx ? ab : ex, qs[i], out[i]));
                }
                stop.request_stop();
                co_await abandoned.join();
                peer.release_replies();
                co_await others.join();
                co_await pipeline_test::query(ex, "SELECT v FROM d", out[3]);
            });
            const std::array<std::string_view, 3> vals{"a", "b", "c"};
            for (std::size_t i = 0; i < 3; ++i) {
                EXPECT_TRUE(i == idx ? (out[i].error_ == (cancel ? backend_error_code::cancelled : backend_error_code::timeout)) : (out[i].value_ == vals[i]));
            }
            EXPECT_TRUE(out[3].value_ == "d" && peer.startups() == 1U);
        }
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.rows_ = {"a"}, .deferred_ = true, .batch_ = 2}, {.rows_ = {"b"}}, {.rows_ = {"c"}}});
        std::array<pipeline_test::outcome, 3> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor();
            stop_source stop;
            const auto st = ex.with_options({.stop_token_ = stop.token()});
            task_group g(connected.worker());
            g.spawn(pipeline_test::query(st, "SELECT v FROM a", out[0]));
            g.spawn(pipeline_test::query(st, "SELECT v FROM b", out[1]));
            stop.request_stop();
            co_await g.join();
            peer.release_replies();
            co_await pipeline_test::query(ex, "SELECT v FROM c", out[2]);
        });
        EXPECT_TRUE(out[0].error_ == backend_error_code::cancelled && out[1].error_ == backend_error_code::cancelled && out[2].value_ == "c" && peer.startups() == 2U);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"a"}, .deferred_ = true, .batch_ = 2}, {.rows_ = {"b"}}, {.rows_ = {"d"}}});
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor(), sh = ex.with_options({.timeout_ = 100ms});
            task_group stmts(connected.worker());
            {
                task_group ab(connected.worker());
                ab.spawn(pipeline_test::query(sh, "SELECT v FROM a", out[0]));
                stmts.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
                co_await ab.join();
            }
            co_await pipeline_test::query(sh, "SELECT v FROM c", out[2]);
            peer.release_replies();
            co_await stmts.join();
            co_await pipeline_test::query(ex, "SELECT v FROM d", out[3]);
        });
        EXPECT_TRUE(out[0].error_ == backend_error_code::timeout && out[1].value_ == "b" && out[2].error_ == backend_error_code::timeout && out[3].value_ == "d");
        EXPECT_EQ(parsed_sql(peer), (std::vector<std::string>{"SELECT v FROM a", "SELECT v FROM b", "SELECT v FROM d"}));
    }

    // 2. Fair FIFO scheduling between pipelined statements and transactions (anti-starvation, cancel unblocking, 2-conn handoff, raw BEGIN retirement).
    const peer_type::postgres_reply begin{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, commit{.column_ = "", .command_ = "COMMIT"};
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"a"}, .deferred_ = true}, begin, commit, {.rows_ = {"b"}}, {.rows_ = {"c"}}, begin, commit, begin, commit});
        std::array<pipeline_test::outcome, 6> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            task_group w(connected.worker());
            w.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            w.spawn(pipeline_test::begin_and_commit(ex, out[3]));
            w.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
            w.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            w.spawn(pipeline_test::begin_and_commit(ex, out[4]));
            w.spawn(pipeline_test::begin_and_commit(ex, out[5]));
            peer.release_replies();
            co_await w.join();
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].value_ == "b" && out[2].value_ == "c" && out[3].value_ == "committed" && out[4].value_ == "committed" && out[5].value_ == "committed");
        EXPECT_EQ(parsed_sql(peer), (std::vector<std::string>{"SELECT v FROM a", "BEGIN", "COMMIT", "SELECT v FROM b", "SELECT v FROM c", "BEGIN", "COMMIT"}));
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"a"}, .deferred_ = true}, {.rows_ = {"b"}}, {.rows_ = {"c"}}});
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            stop_source stop;
            task_group w(connected.worker());
            w.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            w.spawn(pipeline_test::begin_and_commit(ex.with_options({.stop_token_ = stop.token()}), out[3]));
            w.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
            w.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            stop.request_stop();
            peer.release_replies();
            co_await w.join();
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].value_ == "b" && out[2].value_ == "c" && out[3].error_ == backend_error_code::cancelled);
        EXPECT_EQ(parsed_sql(peer), (std::vector<std::string>{"SELECT v FROM a", "SELECT v FROM b", "SELECT v FROM c"}));
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"a"}, .deferred_ = true}, begin, commit, {.rows_ = {"c"}}});
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            stop_source stop;
            task_group w(connected.worker());
            w.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            w.spawn(pipeline_test::begin_and_commit(ex, out[3]));
            w.spawn(pipeline_test::query(ex.with_options({.stop_token_ = stop.token()}), "SELECT v FROM b", out[1]));
            w.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            stop.request_stop();
            peer.release_replies();
            co_await w.join();
        });
        EXPECT_TRUE(out[0].value_ == "a" && out[1].error_ == backend_error_code::cancelled && out[2].value_ == "c" && out[3].value_ == "committed");
        EXPECT_EQ(parsed_sql(peer), (std::vector<std::string>{"SELECT v FROM a", "BEGIN", "COMMIT", "SELECT v FROM c"}));
    }
    {
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{
            {{.rows_ = {"first"}, .hold_ = 1}, begin, commit, {.rows_ = {"on first"}}},
            {{.rows_ = {"first"}, .hold_ = 2}, {.rows_ = {"on second"}}},
        });
        auto cfg = peer.config();
        cfg.pool_size_per_worker_ = 2;
        std::array<pipeline_test::outcome, 4> out;
        test::run_db_client(cfg, {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            task_group stmts(connected.worker()), txs(connected.worker());
            stmts.spawn(pipeline_test::query(ex, "SELECT v FROM a", out[0]));
            stmts.spawn(pipeline_test::query(ex, "SELECT v FROM b", out[1]));
            txs.spawn(pipeline_test::begin_and_commit(ex, out[3]));
            stmts.spawn(pipeline_test::query(ex, "SELECT v FROM c", out[2]));
            peer.release_hold(1);
            co_await txs.join();
            peer.release_hold(2);
            co_await stmts.join();
        });
        EXPECT_TRUE(out[0].value_ == "first" && out[1].value_ == "first" && out[2].value_ == "on second" && out[3].value_ == "committed" && peer.startups() == 2U);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, {begin, {.rows_ = {"fresh"}}});
        std::array<pipeline_test::outcome, 2> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            co_await pipeline_test::execute(ex, "BEGIN", out[0]);
            co_await pipeline_test::query(ex, "SELECT v FROM t", out[1]);
        });
        EXPECT_TRUE(!out[0].error_ && out[1].value_ == "fresh" && peer.startups() == 2U);
    }
    {
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.rows_ = {"h1", "h2"}, .batch_ = 1}, {.rows_ = {"s"}}, begin, commit});
        std::array<pipeline_test::outcome, 3> out;
        test::run_db_client(peer.config(), {.queue_capacity_ = 8}, [&](db_client& connected) -> task<void> {
            const auto ex = connected.executor().with_options({.timeout_ = 5s});
            std::optional<db_stream_result> held(co_await ex.query_stream("SELECT v FROM held"));
            stop_source stop;
            task_group w(connected.worker());
            w.spawn(pipeline_test::begin_and_commit(ex.with_options({.stop_token_ = stop.token()}), out[2]));
            w.spawn(pipeline_test::query(ex, "SELECT v FROM s", out[0]));
            stop.request_stop();
            held.reset();
            w.spawn(pipeline_test::begin_and_commit(ex, out[1]));
            co_await w.join();
        });
        EXPECT_TRUE(out[0].value_ == "s" && out[1].value_ == "committed" && out[2].error_ == backend_error_code::cancelled && peer.startups() == 2U);
        EXPECT_EQ(parsed_sql(peer), (std::vector<std::string>{"SELECT v FROM held", "SELECT v FROM s", "BEGIN", "COMMIT"}));
    }
}
