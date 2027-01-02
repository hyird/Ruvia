#include <array>
#include <barrier>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <future>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/ssl/context.hpp>
#include <asio/ssl/error.hpp>
#include <asio/ssl/stream.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "db/backend_peer_result.h"
#include "db/redis_client_test_support.h"
#include "db/redis_repository_support.h"
#include "http_server_fixture.h"
#include "redis_peer.h"
#include "redis_test_harness.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_entity.h"
#include "ruvia/redis_repository.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace redis_client_runtime_test {
namespace {

using redis_client_test::expect_redis_error;
using redis_client_test::run_redis_on_pool;
using redis_client_test::with_scripted_redis;
using redis_repository_core_tests::with_live_redis_repository;
using ruvia::test::redis_bulk_reply;

RUVIA_MODEL(client_user, RUVIA_REDIS_PREFIX("client_users"), RUVIA_REQUIRED_FIELD(id, std::string, RUVIA_PK), RUVIA_REQUIRED_FIELD(name, std::string));

class redis_peer final {
public:
    enum class mode_type : std::uint8_t { normal,
        coalesced_pings,
        coalesced_arrays,
        coalesced_large,
        reject_then_ping,
        barrier_stall,
        barrier_malformed,
        slow_blocking_connect,
        stall_select,
        reject_identity,
        close_after_reply };

    explicit redis_peer(mode_type mode = mode_type::normal, asio::ssl::context* tls = nullptr) :
        mode_(mode),
        tls_(tls) {
        asio::co_spawn(io_, serve(), [this](std::exception_ptr failure) {
            ruvia::test::check_backend_peer("Redis runtime peer", failure, !acceptor_.is_open());
        });
        thread_ = std::thread([this] {
            io_.run();
        });
    }

    ~redis_peer() {
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            socket_.close(ignored);
            blocking_socket_.close(ignored);
            work_.reset();
        });
        thread_.join();
    }

    [[nodiscard]] ruvia::redis_config config() const {
        return {.host_ = "127.0.0.1", .port_ = port_, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(2), .command_timeout_ = std::chrono::seconds(2)};
    }
    void wait_for(std::promise<void>& p, const char* msg) {
        if (p.get_future().wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
            throw std::runtime_error(msg);
        }
    }
    void wait_for_blocked_command() {
        wait_for(blocked_, "Redis test peer did not receive the command");
    }
    void wait_for_closed_connection() {
        wait_for(closed_, "Redis test peer did not close the connection");
    }
    std::vector<std::vector<std::string>> batch_commands() {
        return batch_commands_.get_future().get();
    }
    std::vector<std::string> authentication_command() const {
        return authentication_;
    }

private:
    asio::awaitable<void> serve() {
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        if (mode_ == mode_type::slow_blocking_connect) {
            asio::co_spawn(io_, serve_connection(socket_, false), [this](std::exception_ptr failure) {
                ruvia::test::check_backend_peer("Redis regular connection", failure, !acceptor_.is_open());
            });
            co_await acceptor_.async_accept(blocking_socket_, asio::use_awaitable);
            co_await serve_connection(blocking_socket_, true);
            co_return;
        }
        for (;;) {
            try {
                if (tls_ != nullptr) {
                    asio::ssl::stream<asio::ip::tcp::socket&> stream(socket_, *tls_);
                    co_await stream.async_handshake(asio::ssl::stream_base::server, asio::use_awaitable);
                    co_await serve_connection(stream, false);
                } else {
                    co_await serve_connection(socket_, false);
                }
            } catch (const std::system_error& err) {
                const bool rejected = mode_ == mode_type::reject_identity && err.code().category() == asio::error::get_ssl_category();
                if (!rejected && err.code() != asio::ssl::error::stream_truncated && !ruvia::test::backend_peer_disconnected(err.code(), !acceptor_.is_open())) {
                    throw;
                }
                if (!acceptor_.is_open()) {
                    co_return;
                }
            }
            std::error_code ignored;
            socket_.close(ignored);
            if (mode_ == mode_type::close_after_reply && first_connection_) {
                closed_.set_value();
            }
            first_connection_ = false;
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        }
    }

    template <typename stream_type>
    asio::awaitable<void> serve_connection(stream_type& stream, bool slow_select) {
        ruvia::test::redis_command_reader reader;
        std::vector<std::vector<std::string>> cmds;
        for (;;) {
            const auto args = co_await reader.read(stream);
            const auto& cmd = args.front();
            if (cmd == "STALL" || cmd == "AUTH" || (cmd == "SELECT" && mode_ == mode_type::stall_select)) {
                if (cmd == "AUTH") {
                    authentication_ = args;
                }
                blocked_.set_value();
                continue;
            }
            std::string reply;
            if ((mode_ == mode_type::barrier_stall || mode_ == mode_type::barrier_malformed) && (cmd == "SET" || cmd == "WAIT" || cmd == "WAITAOF")) {
                cmds.push_back(args);
                if (cmd == "SET") {
                    reply = "+OK\r\n";
                } else {
                    batch_commands_.set_value(cmds);
                    blocked_.set_value();
                    if (mode_ == mode_type::barrier_stall) {
                        continue;
                    }
                    reply = "?invalid\r\n";
                }
            } else if ((mode_ == mode_type::coalesced_pings || mode_ == mode_type::coalesced_arrays || mode_ == mode_type::coalesced_large) && cmd == "PING") {
                if (const auto second = co_await reader.read(stream); second.size() != 1 || second.front() != "PING") {
                    throw std::runtime_error("expected second pipelined PING");
                }
                reply = mode_ == mode_type::coalesced_large ? ("$65537\r\n" + std::string(65537, 'x') + "\r\n+PONG\r\n") : (mode_ == mode_type::coalesced_arrays ? "*3\r\n+\r\n+\r\n+\r\n*3\r\n+\r\n+\r\n+\r\n" : "+PONG\r\n+PONG\r\n");
            } else if (mode_ == mode_type::reject_then_ping && first_connection_ && cmd == "PING") {
                reply = "*1048576\r\n";
            } else if (cmd == "PING") {
                reply = args.size() == 1 ? "+PONG\r\n" : redis_bulk_reply(args[1]);
            } else if (cmd == "GET") {
                reply = "$128\r\n" + std::string(128, 'v') + "\r\n";
            } else if (cmd == "HGETALL") {
                reply = "*4\r\n$2\r\nid\r\n$1\r\n1\r\n$4\r\nname\r\n$128\r\n" + std::string(128, 'n') + "\r\n";
            } else if (cmd == "HMGET") {
                reply = "*" + std::to_string(args.size() >= 2 ? args.size() - 2 : 0) + "\r\n";
                for (std::size_t i = 2; i < args.size(); ++i) {
                    if (args[i] == "id") {
                        reply += "$1\r\n1\r\n";
                    } else if (args[i] == "name") {
                        reply += "$128\r\n" + std::string(128, 'n') + "\r\n";
                    } else {
                        reply += "$-1\r\n";
                    }
                }
            } else if (cmd == "SELECT") {
                if (slow_select) {
                    asio::steady_timer delay(io_, std::chrono::milliseconds(1500));
                    co_await delay.async_wait(asio::use_awaitable);
                }
                reply = "+OK\r\n";
            } else if (cmd == "BLPOP") {
                reply = args[1] == "filled" ? "*2\r\n$6\r\nfilled\r\n$3\r\n" + std::string("a\0b", 3) + "\r\n" : "*-1\r\n";
            } else {
                reply = "-ERR test error\r\n";
            }
            co_await asio::async_write(stream, asio::buffer(reply), asio::use_awaitable);
            if (mode_ == mode_type::close_after_reply && first_connection_) {
                co_return;
            }
        }
    }

    mode_type mode_;
    asio::ssl::context* tls_;
    bool first_connection_{true};
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_{io_, {asio::ip::tcp::v4(), 0}};
    asio::ip::tcp::socket socket_{io_}, blocking_socket_{io_};
    std::uint16_t port_{acceptor_.local_endpoint().port()};
    std::promise<void> blocked_, closed_;
    std::vector<std::string> authentication_{};
    std::promise<std::vector<std::vector<std::string>>> batch_commands_;
    asio::executor_work_guard<asio::io_context::executor_type> work_{asio::make_work_guard(io_)};
    std::thread thread_;
};

struct pool_client final {
    ruvia::worker_pool pool_{{.worker_count_ = 1}};
    ruvia::redis_client client_;

    explicit pool_client(const ruvia::redis_config& cfg) :
        client_(pool_.worker(0), cfg) {
        pool_.start();
    }
    ~pool_client() {
        pool_.join();
    }
    auto submit(ruvia::task<void> task) {
        return pool_.worker(0).submit(std::move(task)).take_value();
    }
};

ruvia::task<void> check_commands(ruvia::redis_client& client) {
    co_await client.connect();
    EXPECT_THROW(co_await client.connect(), std::logic_error);
    const auto redis = client.executor();
    co_await redis.ping();
    const auto retained = co_await redis.get("retained");
    const auto repo = redis.repository<client_user>();
    const auto user = co_await repo.find_first({.where_ = ruvia::redis_column<client_user, "id">() == "1"});
    EXPECT_TRUE(retained.has_value() && user.has_value());
    std::string mutable_ping(128, 'm');
    auto cold_ping = redis.ping(mutable_ping);
    mutable_ping.assign(128, 'n');
    EXPECT_EQ(co_await std::move(cold_ping), std::string(128, 'm'));
    for (int i = 0; i < 16; ++i) {
        auto cold = redis.get(std::string(128, 'k'));
        (void)cold;
        EXPECT_TRUE(co_await redis.ping(std::string(128, 'x')) == std::string(128, 'x') && *retained == std::string(128, 'v') && user->get<"name">() == std::string(128, 'n'));
    }
    co_await expect_redis_error(redis.set("bad", "value"), ruvia::backend_error_code::command_failed);
    co_await redis.ping();
    auto unstarted = redis.get("not-started");
    (void)unstarted;
    co_await client.shutdown();
    co_await client.shutdown();
    EXPECT_THROW((void)redis.get("closed"), std::logic_error);
    EXPECT_THROW((void)repo.key_prefix(), std::logic_error);
    EXPECT_EQ(*retained, std::string(128, 'v'));
}

ruvia::task<void> blocked_command(ruvia::redis_client& client, ruvia::stop_token stop = {}) {
    co_await client.connect();
    auto copied = client.executor().with_options({.stop_token_ = std::move(stop)});
    (void)co_await copied.with_options({}).command("STALL");
}

ruvia::task<void> check_pipeline_abort(ruvia::redis_client& client, ruvia::operation_options opts, ruvia::backend_error_code expected, std::string_view barrier = {}) {
    co_await client.connect();
    std::exception_ptr failure;
    try {
        auto p = client.executor().with_options(std::move(opts)).pipeline();
        barrier.empty() ? (void)p.command("STALL") : (barrier == "WAIT" ? (void)p.set("barrier-key", "value").command(barrier, "1", "0") : (void)p.set("barrier-key", "value").command(barrier, "1", "1", "0"));
        co_await expect_redis_error(std::move(p).exec(), expected);
        co_await client.executor().ping();
        const auto next = co_await client.executor().pipeline().command("PING").exec();
        EXPECT_TRUE(next.size() == 1U && next[0].string() == "PONG");
    } catch (...) {
        failure = std::current_exception();
    }
    co_await client.shutdown();
    if (failure) {
        std::rethrow_exception(failure);
    }
}

}  // namespace

TEST(Ruvia, redis_client_handle_options_and_cancellation_groups) {
    using namespace std::chrono_literals;
    {
        redis_peer peer;
        auto cfg = peer.config();
        cfg.command_timeout_.reset();
        run_redis_on_pool(cfg, [](ruvia::redis_client& c) -> ruvia::task<void> {
            co_await c.connect();
            auto cold = c.executor().with_options({.timeout_ = 5s}).with_options({}).with_options({.timeout_ = 100ms}).with_options({.timeout_ = 5s}).command("STALL");
            (void)co_await ruvia::sleep_for(c.worker(), 250ms);
            const auto t0 = std::chrono::steady_clock::now();
            co_await expect_redis_error(std::move(cold), ruvia::backend_error_code::timeout);
            const auto dt = std::chrono::steady_clock::now() - t0;
            EXPECT_TRUE(dt >= 50ms && dt < 2s);
            ruvia::stop_source s1, s2;
            ruvia::stop_group grp{s1.token(), s2.token()};
            auto cping = [&] {
                return c.executor().with_options({.stop_token_ = grp.token()}).with_options({}).command("PING");
            }();
            s2.request_stop();
            co_await expect_redis_error(std::move(cping), ruvia::backend_error_code::cancelled);
            co_await c.executor().ping();
            co_await c.shutdown();
        });
    }
    for (std::size_t sel = 0; sel != 6; ++sel) {
        redis_peer peer;
        auto cfg = peer.config();
        cfg.command_timeout_.reset();
        std::array<ruvia::stop_source, 6> srcs;
        ruvia::stop_group group{srcs[0].token(), srcs[1].token(), srcs[2].token(), srcs[3].token(), srcs[4].token(), srcs[5].token()};
        ruvia::stop_source old;
        old.request_stop();
        pool_client run(cfg);
        auto pending = run.submit([](ruvia::redis_client& rc, ruvia::stop_token ot, ruvia::stop_token gt) -> ruvia::task<void> {
            co_await rc.connect();
            auto copied = rc.executor().with_options({.stop_token_ = std::move(ot)});
            co_await expect_redis_error(copied.with_options({.stop_token_ = std::move(gt)}).with_options({}).command("STALL"), ruvia::backend_error_code::cancelled);
            co_await rc.shutdown();
        }(run.client_, old.token(), group.token()));
        peer.wait_for_blocked_command();
        srcs[sel].request_stop();
        std::move(pending).take_value();
    }
}

TEST(Ruvia, redis_client_affinity_results_subtree_copy_and_config_guards) {
    {
        redis_peer peer;
        ruvia::worker_pool pool({.worker_count_ = 2});
        ruvia::redis_client client(pool.worker(0), peer.config());
        pool.start();
        EXPECT_THROW(pool.worker(1).submit(client.connect()).take_value().take_value(), std::logic_error);
        pool.worker(0).submit(check_commands(client)).take_value().take_value();
        pool.request_stop();
        pool.join();
    }
    (void)with_scripted_redis({"*2\r\n*2\r\n$20\r\n" + std::string(20, 'a') + "\r\n$20\r\n" + std::string(20, 'b') + "\r\n$1\r\nc\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        ruvia::redis_value v(co_await c.executor().command("NESTED"));
        v = v.array()[0];
        EXPECT_TRUE(v.is_array() && v.array().size() == 2U && v.array()[0].string() == std::string(20, 'a') && v.array()[1].string() == std::string(20, 'b'));
    });

    const ruvia::redis_config dns_cfg{.host_ = "localhost", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}};
    {
        ruvia::worker_pool no_bp({.worker_count_ = 1, .blocking_pool_ = static_cast<ruvia::blocking_pool*>(nullptr)});
        EXPECT_THROW((void)ruvia::redis_client(no_bp.worker(0), dns_cfg), std::invalid_argument);
        no_bp.join();
    }
    {
        ruvia::blocking_pool lookups({.thread_count_ = 1});
        ruvia::worker_pool pool({.worker_count_ = 1, .blocking_pool_ = &lookups});
        {
            ruvia::redis_client ok(pool.worker(0), dns_cfg), idle(pool.worker(0), {.host_ = "127.0.0.1"});
            auto discarded = idle.connect();
            (void)discarded;
            EXPECT_THROW((void)idle.executor(), std::logic_error);
        }
        for (const std::string_view host : {"a::b::c", "-leading.example",
                 "b\xc3\xbc"
                 "cher.example",
                 "host:6379"}) {
            try {
                (void)ruvia::redis_client(pool.worker(0), {.host_ = std::string(host)});
                ADD_FAILURE() << host;
            } catch (const std::invalid_argument& err) {
                EXPECT_EQ(std::string_view(err.what()), "redis host is invalid");
            }
        }
        pool.join();
        lookups.join();
    }
    asio::io_context io;
    asio::ip::tcp::acceptor unused(io);
    unused.open(asio::ip::tcp::v4());
    unused.bind({asio::ip::tcp::v4(), 0});
    // Windows retries a refused loopback connect for ~2s; allow connect_failed instead of timing out first.
    run_redis_on_pool({.host_ = "127.0.0.1", .port_ = unused.local_endpoint().port(), .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(20)}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        co_await expect_redis_error(c.connect(), ruvia::backend_error_code::connect_failed);
        co_await c.shutdown();
    });
}

TEST(Ruvia, redis_pool_reconnect_slow_blocking_connect_and_expire_at) {
    using namespace std::chrono_literals;
    {
        redis_peer peer(redis_peer::mode_type::close_after_reply);
        run_redis_on_pool(peer.config(), [&peer](ruvia::redis_client& c) -> ruvia::task<void> {
            co_await c.connect();
            EXPECT_EQ(co_await c.executor().ping("first"), "first");
            peer.wait_for_closed_connection();
            EXPECT_EQ(co_await c.executor().ping("second"), "second");
            co_await c.shutdown();
        });
    }
    {
        redis_peer peer(redis_peer::mode_type::slow_blocking_connect);
        auto cfg = peer.config();
        cfg.database_ = 1;
        run_redis_on_pool(cfg, [](ruvia::redis_client& c) -> ruvia::task<void> {
            co_await c.connect();
            const auto wait = ruvia::redis_block_wait::for_duration(100ms);
            const std::array<std::string_view, 1> filled{"filled"}, empty{"queue"};
            const auto first = co_await c.executor().blpop(filled, wait);
            EXPECT_TRUE(first && first->key() == "filled" && first->value() == std::string_view("a\0b", 3) && !(co_await c.executor().blpop(empty, wait)).has_value());
            co_await c.shutdown();
        });
    }
    const auto cmds = with_scripted_redis({":1\r\n"}, [](ruvia::redis_client& c) -> ruvia::task<void> {
        EXPECT_TRUE(co_await c.executor().expire_at("session", std::chrono::system_clock::time_point{std::chrono::seconds(2'000'000'000)} + 1001us));
    });
    EXPECT_EQ(cmds, (std::vector<std::vector<std::string>>{{"PEXPIREAT", "session", "2000000000002"}}));
}

TEST(Ruvia, redis_cold_blocking_commands_recheck_stoppable_token) {
    redis_peer peer(redis_peer::mode_type::slow_blocking_connect);
    run_redis_on_pool(peer.config(), [](ruvia::redis_client& client) -> ruvia::task<void> {
        co_await client.connect();
        std::optional<ruvia::stop_source> source(std::in_place);
        const auto redis = client.executor().with_options({.stop_token_ = source->token()});
        auto pop = redis.blpop("filled", ruvia::redis_block_wait::indefinitely());
        auto raw = redis.command("BLPOP", "filled", "0");
        auto barrier = redis.pipeline().command("WAIT", "1", "0").exec();
        auto cleared = redis.pipeline();
        cleared.command("WAITAOF", "1", "1", "0");
        cleared.clear();
        source.reset();
        EXPECT_THROW((void)co_await std::move(pop), std::invalid_argument);
        EXPECT_THROW((void)co_await std::move(raw), std::invalid_argument);
        EXPECT_THROW((void)co_await std::move(barrier), std::invalid_argument);
        const auto replies = co_await std::move(cleared).ping().exec();
        EXPECT_TRUE(replies.size() == 1 && replies.front().string() == "PONG");
        const auto finite = co_await redis.blpop("filled", ruvia::redis_block_wait::for_duration(std::chrono::seconds(1)));
        EXPECT_TRUE(finite && finite->key() == "filled");
        co_await client.shutdown();
    });
}

TEST(Ruvia, redis_pipeline_retires_unsolicited_input_before_next_acquire) {
    redis_client_test::scripted_redis_peer peer({"+PONG\r\n+unsolicited\r\n"});
    pool_client run(ruvia::test::redis_peer_config(peer.port()));
    run.submit([](ruvia::redis_client& client) -> ruvia::task<void> {
        co_await client.connect();
        const auto replies = co_await client.executor().pipeline().command("PING").exec();
        EXPECT_TRUE(replies.size() == 1U && replies.front().string() == "PONG");
    }(run.client_))
        .take_value();
    EXPECT_NO_THROW(peer.wait_for_disconnect());
    run.submit(run.client_.shutdown()).take_value();
}

TEST(Ruvia, redis_pipeline_and_transaction_ownership_barriers_and_outcomes) {
    using namespace std::chrono_literals;
    const std::string bkey("key\0binary", 10);
    std::string bval(64 * 1024, 'v');
    bval[5] = '\0';

    std::vector<ruvia::redis_value> kept;
    (void)with_scripted_redis({redis_bulk_reply(bkey), redis_bulk_reply(bval), redis_bulk_reply("-9223372036854775808"), redis_bulk_reply("member"), redis_bulk_reply(std::string(256, 'n'))}, [&](ruvia::redis_client& c) -> ruvia::task<void> {
        auto cold = [&] {
            auto k = bkey, v = bval;
            auto p = c.executor().pipeline();
            p.get(k).set(k, v).incr_by(k, (std::numeric_limits<std::int64_t>::min)()).zadd(k, 1.5, "member");
            k.assign(128, 'x');
            v.assign(128, 'y');
            return std::move(p).exec();
        }();
        kept = co_await std::move(cold);
        EXPECT_TRUE(kept.size() == 4U && kept[0].string() == bkey && kept[1].string() == bval && kept[2].string() == "-9223372036854775808" && kept[3].string() == "member" && (co_await c.executor().pipeline().get(std::string(256, 'n')).exec()).size() == 1U);
    });
    EXPECT_EQ(kept[0].string(), std::string_view(bkey));

    for (const bool err : {false, true}) {
        const auto cmds = with_scripted_redis({"+OK\r\n", err ? "-ERR barrier failed\r\n" : ":1\r\n", "*2\r\n:1\r\n:1\r\n", "+PONG\r\n"}, [err](ruvia::redis_client& c) -> ruvia::task<void> {
            const auto r = co_await c.executor().with_options({.timeout_ = 1s}).pipeline().set("barrier-key", "value").command("WAIT", "1", "100").command("WAITAOF", "1", "1", "100").exec();
            EXPECT_TRUE(r.size() == 3U && r[0].string() == "OK" && (err ? r[1].is_error() : r[1].integer() == 1) && r[2].array().size() == 2U && r[2].array()[0].integer() == 1 && r[2].array()[1].integer() == 1);
            co_await c.executor().ping();
        });
        EXPECT_EQ(cmds, (std::vector<std::vector<std::string>>{{"SET", "barrier-key", "value"}, {"WAIT", "1", "100"}, {"WAITAOF", "1", "1", "100"}, {"PING"}}));
    }

    for (const int outcome : {0, 1, 2, 3}) {
        std::vector<std::string> wire = outcome == 0 ? std::vector<std::string>{"+OK\r\n", "+QUEUED\r\n", "+QUEUED\r\n", "*2\r\n" + redis_bulk_reply(bval) + redis_bulk_reply(bkey), "+PONG\r\n"} : (outcome == 1 ? std::vector<std::string>{"+OK\r\n", "+QUEUED\r\n", "+QUEUED\r\n", "-EXECABORT discarded\r\n"} : (outcome == 2 ? std::vector<std::string>{"+OK\r\n", "+QUEUED\r\n", "+QUEUED\r\n", "+OK\r\n"} : std::vector<std::string>{"+OK\r\n", "-ERR queue failed\r\n", "-ERR queue failed\r\n", "-EXECABORT discarded\r\n"}));
        const auto cmds = with_scripted_redis(std::move(wire), [outcome, &bkey, &bval](ruvia::redis_client& c) -> ruvia::task<void> {
            auto cold = [&] {
                auto k = bkey, v = bval;
                auto tx = c.executor().multi();
                tx.set(k, v).get(k);
                k.assign(128, 'x');
                v.assign(128, 'y');
                return std::move(tx).exec();
            }();
            if (outcome == 0) {
                const auto r = co_await std::move(cold);
                EXPECT_TRUE(r.size() == 2U && r[0].string() == bval && r[1].string() == bkey);
                co_await c.executor().ping();
            } else {
                co_await expect_redis_error(std::move(cold), outcome == 2 ? ruvia::backend_error_code::protocol_error : ruvia::backend_error_code::command_failed, outcome == 3 ? "queue failed" : (outcome == 1 ? "EXECABORT" : ""));
            }
        });
        EXPECT_TRUE(cmds.size() >= 4U && cmds[0] == (std::vector<std::string>{"MULTI"}) && cmds[1] == (std::vector<std::string>{"SET", bkey, bval}) && cmds[2] == (std::vector<std::string>{"GET", bkey}) && cmds[3] == (std::vector<std::string>{"EXEC"}));
    }
}

TEST(Ruvia, redis_live_pipeline_preserves_nested_replies_and_shared_mget_order) {
    with_live_redis_repository([](ruvia::redis_client& connected) -> ruvia::task<void> {
        using opt_vec = std::vector<std::optional<std::string>>;
        const auto k1 = ruvia::test::isolated_name("ruvia:qa:p:1"), k2 = ruvia::test::isolated_name("ruvia:qa:p:2"), ke = ruvia::test::isolated_name("ruvia:qa:p:e"), km = ruvia::test::isolated_name("ruvia:qa:p:m");
        constexpr std::string_view bin("a\0b", 3);
        const auto redis = connected.executor();
        const auto replies = co_await redis.pipeline().del(km).set(k1, bin).set(k2, "second").set(ke, "").eval("return {17, {'', false, {}, -7}, 'tail'}").mget(k2, km, ke, k1, k2).get(k1).exec();

        opt_vec fwd, bwd;
        ruvia::task_group readers(connected.worker());
        readers.spawn([](ruvia::redis_executor ex, std::string a, std::string b, std::string c, std::string d, opt_vec& out) -> ruvia::task<void> {
            out = co_await ex.mget(a, b, c, d, a);
        }(redis, k1, km, ke, k2, fwd));
        readers.spawn([](ruvia::redis_executor ex, std::string a, std::string b, std::string c, std::string d, opt_vec& out) -> ruvia::task<void> {
            out = co_await ex.mget(a, b, c, d);
        }(redis, k2, ke, km, k1, bwd));
        co_await readers.join();
        (void)co_await redis.del(k1, k2, ke);
        EXPECT_TRUE(fwd == (opt_vec{std::string(bin), std::nullopt, "", "second", std::string(bin)}) && bwd == (opt_vec{"second", "", std::nullopt, std::string(bin)}));
        [&] {
            ASSERT_EQ(replies.size(), 7U);
            const auto nested = replies[4].array(), kids = nested[1].array(), multi = replies[5].array();
            EXPECT_TRUE(replies[0].is_integer() && replies[1].string() == "OK" && nested[0].integer() == 17 && kids[0].string().empty() && kids[1].is_null() && kids[2].array().empty() && kids[3].integer() == -7 && nested[2].string() == "tail" && multi[0].string() == "second" && multi[1].is_null() && multi[2].string().empty() && multi[3].string() == bin && replies[6].string() == bin);
        }();
    });
}

TEST(Ruvia, redis_reply_and_depth_budgets_across_coalesced_and_malformed_frames) {
    for (const auto mode : {redis_peer::mode_type::coalesced_pings, redis_peer::mode_type::coalesced_arrays, redis_peer::mode_type::coalesced_large}) {
        redis_peer peer(mode);
        auto cfg = peer.config();
        cfg.max_reply_bytes_ = mode == redis_peer::mode_type::coalesced_pings ? 7U : (mode == redis_peer::mode_type::coalesced_arrays ? 13U : cfg.max_reply_bytes_);
        run_redis_on_pool(cfg, [mode](ruvia::redis_client& c) -> ruvia::task<void> {
            co_await c.connect();
            const auto r = co_await c.executor().pipeline().command("PING").command("PING").exec();
            EXPECT_TRUE(r.size() == 2U && (mode == redis_peer::mode_type::coalesced_arrays ? (r[0].array().size() == 3U && r[1].array().size() == 3U) : (mode == redis_peer::mode_type::coalesced_large ? (r[0].string() == std::string(65537, 'x') && r[1].string() == "PONG") : (r[0].string() == "PONG" && r[1].string() == "PONG"))));
            co_await c.shutdown();
        });
    }

    std::string nested_300;
    for (int i = 0; i < 100; ++i) {
        nested_300.append("*300\r\n");
    }
    struct budget_case final {
        std::string reply_;
        std::optional<std::size_t> bytes_, depth_;
        bool get_, ok_;
    };
    for (const auto& tc : std::array{budget_case{"$128\r\n" + std::string(128, 'v') + "\r\n", 7, std::nullopt, true, false}, budget_case{"*1048576\r\n", 1024, std::nullopt, false, false}, budget_case{nested_300, 1024, std::nullopt, false, false}, budget_case{"*1\r\n*1\r\n*1\r\n*1\r\n*1\r\n", std::nullopt, 4, false, false}, budget_case{"*1\r\n*1\r\n*1\r\n*1\r\n+PONG\r\n", std::nullopt, 4, false, true}}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        redis_client_test::scripted_redis_peer peer({tc.reply_});
        auto cfg = ruvia::test::redis_peer_config(peer.port());
        if (tc.bytes_) {
            cfg.max_reply_bytes_ = *tc.bytes_;
        }
        if (tc.depth_) {
            cfg.max_array_depth_ = *tc.depth_;
        }
        ruvia::redis_client client(worker.worker(), cfg);
        ruvia::test::drive_backend_client(worker, client, [tc](ruvia::redis_client& c) -> ruvia::task<void> {
            if (!tc.ok_) {
                co_await expect_redis_error(tc.get_ ? c.executor().command("GET", "large") : c.executor().command("PING"), ruvia::backend_error_code::protocol_error);
            } else {
                const auto reply = co_await c.executor().command("PING");
                const ruvia::redis_value* v = &reply;
                for (int i = 0; i < 4; ++i) {
                    EXPECT_TRUE(v->is_array() && v->array().size() == 1U);
                    v = &v->array()[0];
                }
                EXPECT_TRUE(v->is_string() && v->string() == "PONG");
            }
        });
        peer.join();
    }
    redis_peer peer(redis_peer::mode_type::reject_then_ping);
    auto cfg = peer.config();
    cfg.max_reply_bytes_ = 1024;
    run_redis_on_pool(cfg, [](ruvia::redis_client& c) -> ruvia::task<void> {
        co_await c.connect();
        co_await expect_redis_error(c.executor().ping(), ruvia::backend_error_code::protocol_error);
        co_await c.executor().ping();
        co_await c.shutdown();
    });
}

TEST(Ruvia, redis_pipeline_abort_and_barrier_faults_retire_and_reconnect) {
    using namespace std::chrono_literals;
    for (const auto barrier : {"", "WAIT", "WAITAOF"}) {
        const int max_kind = std::string_view(barrier).empty() ? 2 : 4;
        for (int kind = 0; kind < max_kind; ++kind) {
            const bool cancel = kind == 1, pool_to = kind == 2, malformed = kind == 3;
            const auto mode = std::string_view(barrier).empty() ? redis_peer::mode_type::normal : (malformed ? redis_peer::mode_type::barrier_malformed : redis_peer::mode_type::barrier_stall);
            redis_peer peer(mode);
            auto cfg = peer.config();
            cfg.command_timeout_ = pool_to ? 100ms : 5s;
            ruvia::stop_source stop;
            ruvia::operation_options opts{.stop_token_ = stop.token()};
            if (!pool_to) {
                opts.timeout_ = (cancel || malformed) ? 5s : 100ms;
            }
            pool_client run(cfg);
            auto pending = run.submit(check_pipeline_abort(run.client_, opts, malformed ? ruvia::backend_error_code::protocol_error : (cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout), barrier));
            peer.wait_for_blocked_command();
            if (cancel) {
                stop.request_stop();
            }
            std::move(pending).take_value();
            if (!std::string_view(barrier).empty()) {
                EXPECT_EQ(peer.batch_commands(), (std::vector<std::vector<std::string>>{{"SET", "barrier-key", "value"}, std::string_view(barrier) == "WAITAOF" ? std::vector<std::string>{"WAITAOF", "1", "1", "0"} : std::vector<std::string>{"WAIT", "1", "0"}}));
            }
        }
    }
}

TEST(Ruvia, redis_client_stop_shutdown_and_auth_retirement) {
    {
        redis_peer peer;
        pool_client run(peer.config());
        auto pending = run.submit(blocked_command(run.client_));
        peer.wait_for_blocked_command();
        run.pool_.request_stop();
        EXPECT_THROW(std::move(pending).take_value(), ruvia::redis_error);
    }
    {
        redis_peer peer;
        std::array<ruvia::stop_source, 6> srcs;
        ruvia::stop_group group{srcs[0].token(), srcs[1].token(), srcs[2].token(), srcs[3].token(), srcs[4].token(), srcs[5].token()};
        pool_client run(peer.config());
        auto pending = run.submit(blocked_command(run.client_, group.token()));
        peer.wait_for_blocked_command();
        run.client_.request_stop();
        auto c1 = run.submit(run.client_.shutdown()), c2 = run.submit(run.client_.shutdown());
        EXPECT_THROW(std::move(pending).take_value(), ruvia::redis_error);
        std::move(c1).take_value();
        std::move(c2).take_value();
        run.submit(run.client_.shutdown()).take_value();
        run.pool_.request_stop();
        EXPECT_FALSE(group.token().stop_requested());
    }
    for (const bool use_att : {false, true}) {
        redis_peer peer;
        auto cfg = peer.config();
        cfg.password_ = "stall-authentication";
        asio::io_context io;
        ruvia::worker_attachment att(io);
        ruvia::redis_client client(att.worker(), cfg);
        bool cancelled = false;
        auto root = att.worker().submit([](ruvia::redis_client& c, bool& f) -> ruvia::task<void> {
            try {
                co_await c.connect();
            } catch (const ruvia::redis_error&) {
                f = true;
            }
        }(client, cancelled))
                        .take_value();
        std::thread driver([&] {
            use_att ? att.run() : (void)io.run();
        });
        peer.wait_for_blocked_command();
        att.request_stop();
        driver.join();
        std::move(root).take_value();
        EXPECT_TRUE(cancelled && !client.worker().accepting());
    }
    for (const bool user_only : {false, true}) {
        redis_peer peer;
        auto cfg = peer.config();
        user_only ? (void)(cfg.username_ = "app") : (void)(cfg.password_ = "stall-authentication");
        pool_client run(cfg);
        auto conn = run.submit(run.client_.connect());
        peer.wait_for_blocked_command();
        if (user_only) {
            EXPECT_EQ(peer.authentication_command(), (std::vector<std::string>{"AUTH", "app", ""}));
        } else {
            EXPECT_THROW(run.submit(run.client_.connect()).take_value(), std::logic_error);
        }
        auto closing = run.submit(run.client_.shutdown());
        EXPECT_THROW(std::move(conn).take_value(), ruvia::redis_error);
        std::move(closing).take_value();
    }
    for (int i = 0; i < 32; ++i) {
        pool_client run({.pool_size_per_worker_ = 1});
        std::barrier sync(2);
        std::thread closer([&] {
            sync.arrive_and_wait();
            run.client_.request_stop();
        });
        sync.arrive_and_wait();
        run.pool_.request_stop();
        closer.join();
        EXPECT_FALSE(run.client_.worker().accepting());
    }
}

TEST(Ruvia, redis_client_connect_options_startup_limits_and_preflight) {
    using namespace std::chrono_literals;
    for (const bool select : {false, true}) {
        for (const bool cancel : {false, true}) {
            redis_peer peer(select ? redis_peer::mode_type::stall_select : redis_peer::mode_type::normal);
            auto cfg = peer.config();
            cfg.password_ = select ? "" : "stall-authentication";
            cfg.database_ = select ? 1 : 0;
            cfg.connect_timeout_ = cfg.command_timeout_ = 5s;
            ruvia::stop_source stop;
            ruvia::worker_pool pool({.worker_count_ = 1});
            ruvia::redis_client client(pool.worker(0), cfg);
            ruvia::operation_options opts{.timeout_ = cancel ? 5s : 100ms, .stop_token_ = stop.token()};
            auto cold = client.connect(opts);
            opts = {};
            if (!cancel) {
                std::this_thread::sleep_for(150ms);
            }
            const auto t0 = std::chrono::steady_clock::now();
            pool.start();
            auto conn = pool.worker(0).submit(std::move(cold)).take_value();
            peer.wait_for_blocked_command();
            if (cancel) {
                stop.request_stop();
            }
            std::optional<std::error_code> code;
            try {
                std::move(conn).take_value();
            } catch (const ruvia::redis_error& err) {
                code = err.code();
            }
            const auto dt = std::chrono::steady_clock::now() - t0;
            EXPECT_TRUE(cancel || (dt >= 100ms && dt < 2s));
            EXPECT_EQ(code, cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
            pool.worker(0).submit(client.shutdown()).take_value().take_value();
            pool.request_stop();
            pool.join();
        }
    }
    for (const bool cmd_limit : {false, true}) {
        redis_peer peer;
        auto cfg = peer.config();
        cfg.password_ = "stall-authentication";
        cfg.connect_timeout_ = cmd_limit ? 5s : 100ms;
        cfg.command_timeout_ = cmd_limit ? 100ms : 5s;
        run_redis_on_pool(cfg, [](ruvia::redis_client& c) -> ruvia::task<void> {
            const auto t0 = std::chrono::steady_clock::now();
            co_await expect_redis_error(c.connect({.timeout_ = 5s}), ruvia::backend_error_code::timeout);
            EXPECT_LT(std::chrono::steady_clock::now() - t0, 2s);
            co_await c.shutdown();
        });
    }
    for (const bool cancel : {false, true}) {
        run_redis_on_pool({.host_ = "must-not-resolve.invalid", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1}, [cancel](ruvia::redis_client& c) -> ruvia::task<void> {
            ruvia::stop_source stop;
            stop.request_stop();
            ruvia::operation_options opts;
            cancel ? (void)(opts.stop_token_ = stop.token()) : (void)(opts.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now() - 1ms));
            co_await expect_redis_error(c.connect(opts), cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
            co_await c.shutdown();
        });
    }
}

TEST(Ruvia, redis_tls_identity_verification_and_shutdown) {
    ruvia::test::tls_identity id("redis.test");
    {
        redis_peer peer(redis_peer::mode_type::normal, &id.context_);
        auto cfg = peer.config();
        cfg.tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_}, .server_name_ = "redis.test"}};
        run_redis_on_pool(cfg, &check_commands);
    }
    for (const bool trust_ca : {false, true}) {
        redis_peer peer(redis_peer::mode_type::reject_identity, &id.context_);
        auto cfg = peer.config();
        cfg.password_ = "must-not-send";
        cfg.tls_ = {.options_ = {.trust_ = trust_ca ? ruvia::tls_trust_source(ruvia::tls_ca_file{.path_ = id.ca_file_}) : ruvia::tls_trust_source(ruvia::tls_system_trust{}), .server_name_ = trust_ca ? "wrong.test" : "redis.test"}};
        run_redis_on_pool(cfg, [](ruvia::redis_client& c) -> ruvia::task<void> {
            co_await expect_redis_error(c.connect(), ruvia::backend_error_code::connect_failed);
            co_await c.shutdown();
        });
    }
    redis_peer peer(redis_peer::mode_type::normal, &id.context_);
    auto cfg = peer.config();
    cfg.tls_ = {.options_ = {.trust_ = ruvia::tls_ca_file{.path_ = id.ca_file_}, .server_name_ = "redis.test"}};
    pool_client run(cfg);
    {
        auto cold = run.client_.connect();
        (void)cold;
    }
    auto pending = run.submit(blocked_command(run.client_));
    peer.wait_for_blocked_command();
    run.client_.request_stop();
    EXPECT_THROW(std::move(pending).take_value(), ruvia::redis_error);
    run.submit(run.client_.shutdown()).take_value();
}

}  // namespace redis_client_runtime_test
