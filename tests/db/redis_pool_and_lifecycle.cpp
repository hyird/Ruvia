#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <exception>
#include <limits>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "db/backend_peer_result.h"
#include "db/handler_deadline.h"
#include "db/redis_client_test_support.h"
#include "db/redis_peer.h"
#include "http_server_fixture.h"
#include "redis_test_harness.h"
#include "route_test_state.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/async_event.h"
#include "ruvia/context.h"
#include "ruvia/http_server.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/redis_subscription.h"
#include "ruvia/request_stream.h"
#include "ruvia/router.h"
#include "ruvia/routes.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace redis_client_test {
namespace {

struct peer_base {
    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_{io_, {asio::ip::address_v4::loopback(), 0}};
    const std::uint16_t port_{acceptor_.local_endpoint().port()};
    std::thread thread_;

    [[nodiscard]] std::uint16_t port() const {
        return port_;
    }
    void spawn(asio::awaitable<void> task) {
        asio::co_spawn(io_, std::move(task), [this](std::exception_ptr failure) {
            ruvia::test::check_backend_peer("Redis pool peer", failure, !acceptor_.is_open());
        });
    }
    void start(asio::awaitable<void> task) {
        spawn(std::move(task));
        thread_ = std::thread([this] {
            io_.run();
        });
    }
};

struct delayed_connect_redis_peer final : peer_base {
    delayed_connect_redis_peer() {
        start(serve());
    }
    ~delayed_connect_redis_peer() {
        stop_redis_peer(thread_, acceptor_, socket_);
    }
    asio::awaitable<void> serve() {
        using namespace std::chrono_literals;
        asio::steady_timer timer(io_);
        ruvia::test::redis_command_reader reader;
        auto reply = [&](std::string_view wire, std::chrono::milliseconds delay) -> asio::awaitable<void> {
            (void)co_await reader.read(socket_);
            if (delay > 0ms) {
                timer.expires_after(delay);
                co_await timer.async_wait(asio::use_awaitable);
            }
            co_await asio::async_write(socket_, asio::buffer(wire), asio::use_awaitable);
        };
        std::error_code ignored;
        try {
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
            co_await reply("+OK\r\n", 0ms);
            co_await reply("$4\r\nhold\r\n", 200ms);
            co_await reply("$6\r\nparked\r\n", 180ms);
            socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ignored);
            socket_.close(ignored);
            reader = {};
            co_await acceptor_.async_accept(socket_, asio::use_awaitable);
            co_await reply("+OK\r\n", 180ms);
            co_await reply("$11\r\nreconnected\r\n", 180ms);
        } catch (...) {
            socket_.close(ignored);
            throw;
        }
        socket_.close(ignored);
    }
    asio::ip::tcp::socket socket_{io_};
};

struct two_pool_redis_peer final : peer_base {
    two_pool_redis_peer(std::vector<std::string> regular, std::vector<std::string> blocking) :
        scripts_{redis_reply_script{std::move(regular)}, redis_reply_script{std::move(blocking)}} {
        start(accept_both());
    }
    ~two_pool_redis_peer() {
        stop();
    }
    void stop() {
        stop_redis_peer(thread_, acceptor_, sockets_[0], sockets_[1]);
    }
    asio::awaitable<void> accept_both() {
        for (std::size_t i = 0; i < 2; ++i) {
            co_await acceptor_.async_accept(sockets_[i], asio::use_awaitable);
            spawn(serve(i));
        }
    }
    asio::awaitable<void> serve(std::size_t i) {
        for (;;) {
            const auto rep = scripts_[i].next_reply(co_await scripts_[i].reader_.read(sockets_[i]));
            if (rep.empty()) {
                co_return;
            }
            co_await asio::async_write(sockets_[i], asio::buffer(rep), asio::use_awaitable);
        }
    }
    std::array<asio::ip::tcp::socket, 2> sockets_{asio::ip::tcp::socket(io_), asio::ip::tcp::socket(io_)};
    std::array<redis_reply_script, 2> scripts_;
};

struct batch_wave_redis_peer final : peer_base {
    explicit batch_wave_redis_peer(std::size_t wave_size) :
        wave_size_(wave_size) {
        start(serve());
    }
    ~batch_wave_redis_peer() {
        stop();
    }
    void release_wave(std::size_t replies) {
        asio::post(io_, [this, replies] {
            replied_wave_ = true;
            std::string wire = "v1\r\n";
            for (std::size_t i = 2; i < replies; ++i) {
                wire += ruvia::test::redis_bulk_reply("v" + std::to_string(i));
            }
            std::error_code ec;
            asio::write(socket_, asio::buffer(wire), ec);
            if (ec && !ruvia::test::backend_peer_disconnected(ec, !acceptor_.is_open())) {
                ADD_FAILURE() << "writing Redis reply wave: " << ec;
            }
        });
    }
    void stop() {
        stop_redis_peer(thread_, acceptor_, socket_);
    }
    asio::awaitable<void> serve() {
        std::error_code ec;
        co_await acceptor_.async_accept(socket_, asio::use_awaitable);
        ++accepts_;
        std::array<char, 4096> buf{};
        ruvia::test::redis_command_reader reader;
        for (;;) {
            const auto n = co_await socket_.async_read_some(asio::buffer(buf), asio::redirect_error(asio::use_awaitable, ec));
            if (ec) {
                if (!ruvia::test::backend_peer_disconnected(ec, !acceptor_.is_open())) {
                    throw std::system_error(ec, "reading Redis reply wave");
                }
                if (!replied_wave_ || !acceptor_.is_open()) {
                    co_return;
                }
                socket_.close(ec);
                co_await acceptor_.async_accept(socket_, asio::use_awaitable);
                ++accepts_;
                reader = {};
                continue;
            }
            reader.append({buf.data(), n});
            while (reader.take_command()) {
                ++received_;
                if (replied_wave_) {
                    asio::write(socket_, asio::buffer(std::string_view("$5\r\nafter\r\n")));
                } else if (received_ == wave_size_) {
                    asio::write(socket_, asio::buffer(std::string_view("$2\r\nv0\r\n$2\r\n")));
                }
            }
        }
    }
    std::size_t wave_size_, received_{0};
    asio::ip::tcp::socket socket_{io_};
    std::atomic<std::size_t> accepts_{0};
    bool replied_wave_{false};
};

template <typename t>
concept can_legacy_use_redis = requires(t& h, const ruvia::redis_config& cfg) { ruvia::use_redis(h, cfg); };
template <typename t>
concept can_rvalue_watch_tx = requires(t&& tx) { std::move(tx).get("k"); } || requires(t&& tx) { std::move(tx).command("PING"); } || requires(t& tx) { std::move(tx.queue()).set("k", "v"); } || requires(t& tx) { std::move(tx.queue()).command("PING"); };

static_assert(!can_legacy_use_redis<ruvia::test_app> && !can_rvalue_watch_tx<ruvia::redis_watch_session>);
static_assert(ruvia::redis_direct_unpackable<std::unordered_map<std::string, std::int64_t>> && !ruvia::redis_direct_unpackable<std::string_view> && !ruvia::redis_direct_unpackable<int&> && !ruvia::redis_direct_unpackable<std::pair<const std::int64_t&, std::string>>);

class contract_redis_install_controller final {
public:
    static void routes(ruvia::routes& r) {
        auto group = r.group("/contract-redis-install");
        group.get("/default", &contract_redis_install_controller::check_default);
        group.get("/borrowed", &contract_redis_install_controller::ping_borrowed);
    }

private:
    ruvia::task<ruvia::http_response> check_default(ruvia::buffered_context& c) {
        try {
            (void)ruvia::redis(c);
            co_return ruvia::response::text("configured");
        } catch (const ruvia::redis_error& err) {
            if (err.code() == ruvia::backend_error_code::not_configured) {
                co_return ruvia::response::text("not_configured");
            }
            throw;
        }
    }
    ruvia::task<ruvia::http_response> ping_borrowed(ruvia::buffered_context& c) {
        co_return ruvia::response::text(co_await ruvia::redis(c, "borrowed").ping("bound-pong"));
    }
};

}  // namespace

TEST(Ruvia, redis_client_config_validation) {
    using namespace std::chrono_literals;
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    EXPECT_THROW((void)ruvia::redis_client(worker.worker(), {.port_ = 0}), std::invalid_argument);
    static_assert(std::same_as<decltype(ruvia::redis_config{}.tls_.mode_), ruvia::client_tls_mode>);
    for (const auto field : {&ruvia::redis_config::connect_timeout_, &ruvia::redis_config::command_timeout_, &ruvia::redis_config::acquire_timeout_, &ruvia::redis_config::subscription_ping_interval_}) {
        ruvia::redis_config cfg{.tls_ = {.mode_ = ruvia::client_tls_mode::disabled}};
        for (const auto invalid : {0ms, -1ms}) {
            cfg.*field = invalid;
            EXPECT_THROW((void)ruvia::redis_client(worker.worker(), cfg), std::invalid_argument);
        }
    }
}

TEST(Ruvia, redis_blocking_timeout_cancellation_and_command_grammar) {
    using namespace std::chrono_literals;
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    ruvia::redis_config config;
    config.command_timeout_ = 1ms;
    ruvia::test::with_connected_redis_client(worker, config, [](ruvia::redis_client& client) -> ruvia::task<void> {
        static constexpr auto timeout = 20ms;
        const auto redis = client.executor(), bounded = redis.with_options({.timeout_ = timeout});
        const std::array<std::string_view, 1> keys{"queue"};
        const std::array streams{ruvia::redis_stream_read_view{.stream_ = "events", .id_ = ">"}};
        const auto expect_to = [](auto op) -> ruvia::task<void> {
            const auto t0 = std::chrono::steady_clock::now();
            co_await expect_redis_error(std::move(op), ruvia::backend_error_code::timeout);
            EXPECT_GE(std::chrono::steady_clock::now() - t0, timeout);
        };
        const auto huge = ruvia::redis_block_wait::for_duration(std::chrono::duration<std::uint64_t, std::milli>{(std::numeric_limits<std::uint64_t>::max)()});
        for (const auto wait : {ruvia::redis_block_wait::for_duration(1s), huge}) {
            co_await expect_to(bounded.blpop(keys, wait));
            co_await expect_to(bounded.xread(streams, {.block_ = wait}));
            co_await expect_to(bounded.xread_group("w", "c", streams, {.block_ = wait}));
        }
        co_await expect_to(bounded.command("BLPOP", "queue", "1"));
        co_await expect_to(bounded.command<ruvia::redis_key_value>("BLPOP", "queue", "1"));
        co_await expect_to(bounded.command("XREAD", "MAXCOUNT", "1", "MAXSIZE", "100", "BLOCK", "0", "STREAMS", "events", "$"));
        co_await expect_to(bounded.command("XREADGROUP", "MAXSIZE", "100", "BLOCK", "0", "GROUP", "w", "c", "STREAMS", "events", ">"));

        for (const auto& args : std::array<std::vector<std::string_view>, 7>{{{"SELECT", "1"}, {"CLIENT", "REPLY", "OFF"}, {"HELLO", "3"}, {"ASKING"}, {"unsubscribe", "a", "b"}, {"PUNSUBSCRIBE", "a"}, {"SUNSUBSCRIBE", "a"}}}) {
            EXPECT_THROW((void)redis.command(std::span<const std::string_view>(args)), std::invalid_argument);
        }
        for (const auto word : {"WAIT", "wait", "WaItAoF"}) {
            EXPECT_THROW((void)bounded.command(word, "1", "1000"), std::invalid_argument);
            auto tx = bounded.multi();
            EXPECT_THROW(tx.command(word, "1", "1000"), std::invalid_argument);
        }
        for (const auto bad : {(std::numeric_limits<std::int64_t>::min)(), std::int64_t{-1}, std::int64_t{0}}) {
            EXPECT_THROW((void)redis.scan({.count_ = bad}), std::invalid_argument);
            EXPECT_THROW((void)redis.xread(streams, {.count_ = bad}), std::invalid_argument);
            EXPECT_THROW((void)redis.xread_group("w", "c", streams, {.count_ = bad}), std::invalid_argument);
        }
        for (const auto bad : {static_cast<std::uint64_t>((std::numeric_limits<std::int64_t>::max)()) + 1, (std::numeric_limits<std::uint64_t>::max)()}) {
            EXPECT_THROW((void)redis.scan({.count_ = bad}), std::invalid_argument);
            EXPECT_THROW((void)redis.xread(streams, {.count_ = bad}), std::invalid_argument);
            EXPECT_THROW((void)redis.xread_group("w", "c", streams, {.count_ = bad}), std::invalid_argument);
        }

        auto pipe = redis.pipeline();
        for (const auto& args : std::array<std::vector<std::string_view>, 3>{{{"XREADGROUP", "GROUP", "g", "c", "CLAIM", "1000", "BLOCK", "0", "STREAMS", "s", ">"}, {"xreadgroup", "GROUP", "g", "c", "COUNT", "1", "claim", "5", "NOACK", "block", "10", "STREAMS", "s", ">"}, {"XREADGROUP", "MAXCOUNT", "1", "BLOCK", "0", "GROUP", "g", "c", "STREAMS", "s", ">"}}}) {
            EXPECT_THROW(pipe.command(std::span<const std::string_view>(args)), std::invalid_argument);
        }
        pipe.command("XREADGROUP", "GROUP", "g", "c", "CLAIM", "1000", "NOACK", "STREAMS", "s", ">").command("XREAD", "COUNT", "1", "STREAMS", "s", "0");
        for (const auto& args : std::array<std::vector<std::string_view>, 4>{{{"XREADGROUP", "GROUP", "g", "c", "LATER", "STREAMS", "s", ">"}, {"XREADGROUP", "COUNT", "1", "STREAMS", "s", ">"}, {"XREAD", "CLAIM", "1000", "BLOCK", "0", "STREAMS", "s", "0"}, {"XREAD", "NOACK", "STREAMS", "s", "0"}}}) {
            const std::span<const std::string_view> cmd(args);
            EXPECT_THROW((void)redis.command(cmd), std::invalid_argument);
            EXPECT_THROW(pipe.command(cmd), std::invalid_argument);
        }

        ruvia::stop_source cancel;
        cancel.request_stop();
        const auto c = redis.with_options({.stop_token_ = cancel.token()});
        for (const auto wait : {ruvia::redis_block_wait::indefinitely(), huge}) {
            co_await expect_redis_error(c.blpop(keys, wait), ruvia::backend_error_code::cancelled);
            co_await expect_redis_error(c.xread(streams, {.block_ = wait}), ruvia::backend_error_code::cancelled);
            co_await expect_redis_error(c.xread_group("w", "c", streams, {.block_ = wait}), ruvia::backend_error_code::cancelled);
        }
        co_await expect_redis_error(c.command("BLPOP", "queue", "0"), ruvia::backend_error_code::cancelled);
    });
}

TEST(Ruvia, redis_request_cancellation_preserved_with_user_token) {
    using namespace std::chrono_literals;
    struct cancellation_probe final {
        bool pipeline_;
        ruvia::stop_source user_{};
        ruvia::async_event waiting_{};
        std::optional<bool> by_request_{};
    };
    class cancellation_controller final {
    public:
        static void routes(ruvia::routes& r) {
            r.add("GET", "/wait", &cancellation_controller::wait);
        }

    private:
        ruvia::task<ruvia::http_response> wait(ruvia::buffered_context& c) {
            auto& probe = *c.state().get<cancellation_probe*>();
            probe.waiting_.set();
            try {
                const auto rx = ruvia::redis(c).with_options({.stop_token_ = probe.user_.token()});
                if (probe.pipeline_) {
                    (void)co_await rx.pipeline().ping().exec();
                } else {
                    const std::array<std::string_view, 1> keys{"queue"};
                    (void)co_await rx.blpop(keys, ruvia::redis_block_wait::indefinitely());
                }
            } catch (const ruvia::redis_error& err) {
                probe.by_request_ = err.code() == ruvia::backend_error_code::cancelled && !probe.user_.stop_requested();
            }
            co_return ruvia::response::text("done");
        }
    };
    for (const bool pipeline : {false, true}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment attachment(io);
        ruvia::test::tcp_port_reservation port(io);
        ruvia::test::with_connected_redis_client(attachment, {}, [&](ruvia::redis_client& client) -> ruvia::task<void> {
            const auto worker = attachment.worker();
            ruvia::stop_source done;
            cancellation_probe probe{pipeline};
            ruvia::router routes(worker);
            routes.install(ruvia::bind_client(client)).use(ruvia::test::provide_state{&probe}).controller<cancellation_controller>();
            routes.freeze();
            ruvia::http_server server(worker, {.request_stream_ = [&routes](ruvia::request_stream& s) {
                return routes.dispatch(s);
            }});
            server.append_listener({.address_ = "127.0.0.1", .service_ = ruvia::http_service{.port_ = port.endpoint().port(), .dispatch_ = ruvia::http_dispatch::request_stream}});
            co_await server.start();
            asio::ip::tcp::socket peer(io);
            const auto connected = co_await ruvia::async_asio([&](auto h) {
                peer.async_connect(port.endpoint(), std::move(h));
            });
            if (connected.failed()) {
                co_await server.shutdown();
                throw std::system_error(connected.code(), "connecting Redis cancellation probe");
            }
            constexpr std::string_view req = "GET /wait HTTP/1.1\r\nHost: 127.0.0.1\r\n\r\n";
            const auto written = co_await ruvia::async_asio<std::size_t>([&](auto h) {
                asio::async_write(peer, asio::buffer(req), std::move(h));
            });
            if (written.failed()) {
                co_await server.shutdown();
                throw std::system_error(written.code(), "writing Redis cancellation probe");
            }
            EXPECT_EQ(co_await probe.waiting_.wait(worker, {.timeout_ = 2s}), ruvia::wait_status::value);
            ruvia::task_group safety(worker);
            safety.spawn([](const ruvia::worker_ref& w, ruvia::stop_source& u, ruvia::stop_token d) -> ruvia::task<void> {
                if (co_await ruvia::sleep_for(w, 5s, std::move(d)) == ruvia::sleep_status::elapsed) {
                    u.request_stop();
                }
            }(worker, probe.user_, done.token()));
            co_await server.shutdown();
            done.request_stop();
            co_await safety.join();
            ruvia::test::close_socket(peer);
            EXPECT_EQ(probe.by_request_, std::optional<bool>(true));
        });
    }
}

TEST(Ruvia, redis_connect_auth_eof_tls_deferral_and_owned_result_lifetime) {
    using namespace std::chrono_literals;
    {
        scripted_redis_peer peer({std::string{}});
        run_redis_on_pool({.host_ = "127.0.0.1", .port_ = peer.port(), .password_ = "secret", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = 2s}, [](ruvia::redis_client& c) -> ruvia::task<void> {
            co_await expect_redis_error(c.connect(), ruvia::backend_error_code::connect_failed);
            co_await c.shutdown();
        });
        peer.join();
        EXPECT_TRUE(peer.commands().size() == 1U && peer.commands().front().front() == "AUTH");
    }
    const std::string expected(256, 'v');
    std::optional<ruvia::redis_value> retained;
    (void)with_scripted_redis({ruvia::test::redis_bulk_reply(expected)}, [&](ruvia::redis_client& c) -> ruvia::task<void> {
        retained.emplace(co_await c.executor().command("GET", "key"));
    });
    EXPECT_TRUE(retained && retained->string() == expected);

    ruvia::test::tls_identity identity("localhost");
    ruvia::redis_config tls_cfg{.host_ = "127.0.0.1", .port_ = 6379};
    tls_cfg.tls_.options_.trust_ = ruvia::tls_ca_file{.path_ = identity.ca_file_.parent_path() / "absent-client-ca.pem"};
    run_redis_on_pool(tls_cfg, [](ruvia::redis_client& c) -> ruvia::task<void> {
        co_await expect_redis_error(c.connect(), ruvia::backend_error_code::connect_failed);
        co_await c.shutdown();
    });
}

TEST(Ruvia, redis_script_fallback_shares_command_timeout) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    for (const bool direct : {false, true}) {
        // Neither exchange alone exceeds the limit, but their sum does.
        scripted_redis_peer peer({"-NOSCRIPT No matching script.\r\n", ":42\r\n"}, 150ms);
        auto config = test::redis_peer_config(peer.port());
        config.command_timeout_ = 225ms;
        decltype(auto) io = test::new_test_io_context();
        worker_attachment worker(io);
        redis_client client(worker.worker(), config);
        test::drive_backend_client(worker, client, [direct](redis_client& connected) -> task<void> {
            const redis_script script("return 42");
            const auto redis = connected.executor();
            if (direct) {
                co_await expect_redis_error(redis.eval_script<std::int64_t>(script, {}, {}), backend_error_code::timeout);
            } else {
                co_await expect_redis_error(redis.eval_script(script, {}, {}), backend_error_code::timeout);
            }
        });
        peer.stop();
    }
}

TEST(Ruvia, redis_command_timeout_starts_after_slot_admission_and_connect) {
    using namespace std::chrono_literals;
    delayed_connect_redis_peer peer;
    std::optional<std::string> hold, parked, reconnected;
    run_redis_on_pool({.host_ = "127.0.0.1", .port_ = peer.port(), .password_ = "secret", .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = 5s, .command_timeout_ = 300ms, .acquire_timeout_ = 5s}, [&](ruvia::redis_client& c) -> ruvia::task<void> {
        co_await c.connect();
        ruvia::task_group tasks(c.worker());
        tasks.spawn([](ruvia::redis_client& x, std::optional<std::string>& out) -> ruvia::task<void> {
            const auto rep = co_await x.executor().pipeline().get("hold").exec();
            if (rep.size() == 1 && rep[0].is_string()) {
                out = std::string(rep[0].string());
            }
        }(c, hold));
        tasks.spawn([](ruvia::redis_client& x, std::optional<std::string>& out) -> ruvia::task<void> {
            if (const auto v = co_await x.executor().command("GET", "parked"); v.is_string()) {
                out = std::string(v.string());
            }
        }(c, parked));
        co_await tasks.join();
        (void)co_await ruvia::sleep_for(c.worker(), 15ms);
        if (const auto v = co_await c.executor().command("GET", "reconnected"); v.is_string()) {
            reconnected = std::string(v.string());
        }
        co_await c.shutdown();
    });
    EXPECT_TRUE(hold == "hold" && parked == "parked" && reconnected == "reconnected");
}

TEST(Ruvia, redis_executor_xread_and_info_encode_decode_and_route_blocking_pool) {
    using namespace std::chrono_literals;
    const auto srep = [](std::string_view k) {
        return "*2\r\n*2\r\n" + ruvia::test::redis_bulk_reply(k) + "*1\r\n*2\r\n$3\r\n1-0\r\n*2\r\n$1\r\nk\r\n$1\r\nv\r\n*2\r\n$7\r\nstreamB\r\n*1\r\n*2\r\n$3\r\n2-0\r\n*2\r\n$1\r\nx\r\n$1\r\ny\r\n";
    };
    const std::string info_all = "# Server\r\nredis_version:7.0.0\r\n", info_mem = "# Memory\r\nused_memory:1024\r\n";
    two_pool_redis_peer peer({srep(""), srep(""), ruvia::test::redis_bulk_reply(info_all), ruvia::test::redis_bulk_reply(info_mem), ruvia::test::redis_bulk_reply(info_mem)}, {"$-1\r\n", srep("streamA")});
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::worker_attachment worker(io);
    ruvia::redis_client client(worker.worker(), {.host_ = "127.0.0.1", .port_ = peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .blocking_pool_size_per_worker_ = 1});
    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor();
        const std::array<ruvia::redis_stream_read_view, 0> empty{};
        const std::array bad_id{ruvia::redis_stream_read_view{.stream_ = "streamA", .id_ = ""}};
        EXPECT_THROW((void)redis.xread(empty), std::invalid_argument);
        EXPECT_THROW((void)redis.xread(bad_id), std::invalid_argument);
        EXPECT_THROW((void)redis.xread_group("group", "consumer", empty), std::invalid_argument);
        EXPECT_THROW((void)redis.xread_group("group", "consumer", bad_id), std::invalid_argument);

        const std::array streams{ruvia::redis_stream_read_view{.stream_ = "streamA", .id_ = "0-0"}, ruvia::redis_stream_read_view{.stream_ = "streamB", .id_ = "1-0"}};
        const std::array nb_s{ruvia::redis_stream_read_view{.stream_ = "", .id_ = "0-0"}, streams[1]};
        const auto nb = co_await redis.xread(nb_s, {.count_ = ruvia::redis_positive_count(5)});
        const std::array grp_s{ruvia::redis_stream_read_view{.stream_ = "", .id_ = ">"}, ruvia::redis_stream_read_view{.stream_ = "streamB", .id_ = ">"}};
        const auto grp = co_await redis.xread_group("group", "consumer", grp_s);
        EXPECT_TRUE(nb && nb->size() == 2U && (*nb)[0].stream().empty() && (*nb)[0].entries()[0].id() == "1-0" && (*nb)[0].entries()[0].fields()[0].key() == "k" && (*nb)[1].stream() == "streamB" && grp && grp->size() == 2U && grp->front().stream().empty() && grp->front().entries().front().id() == "1-0");
        EXPECT_FALSE((co_await redis.with_options({.timeout_ = 2s}).xread(streams, {.count_ = ruvia::redis_positive_count(2), .block_ = ruvia::redis_block_wait::for_duration(250ms)})).has_value());
        const auto bp = co_await redis.with_options({.timeout_ = 2s}).xread(streams, {.block_ = ruvia::redis_block_wait::indefinitely()});
        const auto all = co_await redis.info();
        const auto mem = co_await redis.info("memory");
        const auto pipe = co_await redis.pipeline().info("memory").exec();
        EXPECT_TRUE(bp && bp->size() == 2U && all == info_all && mem == info_mem && pipe.size() == 1U && pipe[0].string() == info_mem);
    });
    peer.stop();
    EXPECT_EQ(peer.scripts_[0].commands_, (std::vector<std::vector<std::string>>{{"XREAD", "COUNT", "5", "STREAMS", "", "streamB", "0-0", "1-0"}, {"XREADGROUP", "GROUP", "group", "consumer", "STREAMS", "", "streamB", ">", ">"}, {"INFO"}, {"INFO", "memory"}, {"INFO", "memory"}}));
    EXPECT_EQ(peer.scripts_[1].commands_, (std::vector<std::vector<std::string>>{{"XREAD", "COUNT", "2", "BLOCK", "250", "STREAMS", "streamA", "streamB", "0-0", "1-0"}, {"XREAD", "BLOCK", "0", "STREAMS", "streamA", "streamB", "0-0", "1-0"}}));
}

TEST(Ruvia, redis_pool_shared_pipeline_drains_cancelled_head_and_middle_reply) {
    using namespace std::chrono_literals;
    for (const bool raw_head : {true, false}) {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        batch_wave_redis_peer peer(4);
        ruvia::redis_client client(worker.worker(), ruvia::test::redis_peer_config(peer.port()));
        std::array<std::optional<std::string>, 4> values{};
        std::array<std::optional<std::error_code>, 2> cancelled{};
        std::optional<std::string> after;
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto redis = connected.executor().with_options({.timeout_ = 5s});
            ruvia::stop_source cancel;
            ruvia::task_group first(connected.worker()), live(connected.worker()), drop(connected.worker());
            auto get_into = [](ruvia::redis_executor ex, std::string k, std::optional<std::string>& out) -> ruvia::task<void> {
                out = co_await ex.get(k);
            };
            auto cget = [](ruvia::redis_executor ex, std::string k, bool raw, std::optional<std::string>& out, std::optional<std::error_code>& ec) -> ruvia::task<void> {
                try {
                    out = raw ? std::optional<std::string>((co_await ex.command("GET", k)).take_string()) : co_await ex.command<std::optional<std::string>>("GET", k);
                } catch (const ruvia::redis_error& err) {
                    ec = err.code();
                }
            };
            first.spawn(get_into(redis, "k0", values[0]));
            drop.spawn(cget(redis.with_options({.stop_token_ = cancel.token()}), "k1", raw_head, values[1], cancelled[0]));
            drop.spawn(cget(redis.with_options({.stop_token_ = cancel.token()}), "k2", false, values[2], cancelled[1]));
            live.spawn(get_into(redis, "k3", values[3]));
            co_await first.join();
            cancel.request_stop();
            co_await drop.join();
            peer.release_wave(4);
            co_await live.join();
            after = co_await redis.get("k_after");
        });
        peer.stop();
        EXPECT_TRUE(peer.accepts_.load() == 1U && cancelled[0] == ruvia::backend_error_code::cancelled && cancelled[1] == ruvia::backend_error_code::cancelled && values[0] == "v0" && !values[1] && !values[2] && values[3] == "v3" && after == "after");
    }
}

ruvia::task<void> expect_wave_reply(ruvia::task<std::optional<std::string>> request, std::string_view expected) {
    EXPECT_EQ(co_await std::move(request), expected);
}

TEST(Ruvia, redis_shared_pipeline_rejects_unsolicited_reply_before_next_wave) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    decltype(auto) io = test::new_test_io_context();
    worker_attachment worker(io);
    batch_wave_redis_peer peer(3);
    redis_client client(worker.worker(), test::redis_peer_config(peer.port()));
    test::drive_backend_client(worker, client, [&peer](redis_client& connected) -> task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        stop_source cancel;
        task_group first(connected.worker()), head(connected.worker()), live(connected.worker());
        first.spawn(expect_wave_reply(redis.get("k0"), "v0"));
        head.spawn(expect_redis_error(redis.with_options({.stop_token_ = cancel.token()}).get("k1"), backend_error_code::cancelled));
        live.spawn(expect_wave_reply(redis.get("k2"), "v2"));
        co_await first.join();
        cancel.request_stop();
        co_await head.join();
        // The abandoned head stalls admission until its reply is drained.
        // v3 arrives alongside v2, before the next wave can write k3.
        live.spawn(expect_redis_error(redis.get("k3"), backend_error_code::protocol_error));
        peer.release_wave(4);
        co_await live.join();
        EXPECT_EQ(co_await redis.get("k_after"), "after");
    });
    peer.stop();
    EXPECT_EQ(peer.accepts_.load(), 2U);
}

TEST(Ruvia, redis_pool_releases_slot_when_only_cancelled_tail_remains) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    decltype(auto) io = test::new_test_io_context();
    worker_attachment worker(io);
    batch_wave_redis_peer peer(3);
    auto config = test::redis_peer_config(peer.port());
    config.command_timeout_ = std::nullopt;
    redis_client client(worker.worker(), config);
    test::drive_backend_client(worker, client, [&peer](redis_client& connected) -> task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        stop_source cancel;
        task_group first(connected.worker()), live(connected.worker()), tail(connected.worker());
        first.spawn(expect_wave_reply(redis.get("k0"), "v0"));
        live.spawn(expect_wave_reply(redis.get("k1"), "v1"));
        tail.spawn(expect_redis_error(redis.with_options({.stop_token_ = cancel.token()}).get("k2"), backend_error_code::cancelled));
        co_await first.join();
        cancel.request_stop();
        co_await tail.join();
        peer.release_wave(2);
        co_await live.join();
        EXPECT_EQ(co_await redis.get("k_after"), "after");
    });
    peer.stop();
    EXPECT_EQ(peer.accepts_.load(), 2U);
}

TEST(Ruvia, redis_live_empty_pipeline_skips_outbound_io_but_empty_multi_executes) {
    using namespace ruvia;
    const auto port = test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT";
    }
    test_app app;
    app.install(use_redis(redis_config{.port_ = *port, .tls_ = {.mode_ = client_tls_mode::disabled}})).on_not_found([](context& c) -> task<http_response> {
        const auto executor = redis(c);
        const auto* metrics = c.worker_services().io_metrics();
        if (metrics == nullptr) {
            throw std::logic_error("missing request I/O metrics");
        }
        stop_source stop;
        auto cancelled = executor.with_options({.stop_token_ = stop.token()}).pipeline().exec();
        stop.request_stop();
        co_await expect_redis_error(std::move(cancelled), backend_error_code::cancelled);
        const auto expired = operation_timeout(std::chrono::steady_clock::now());
        co_await expect_redis_error(executor.with_options({.timeout_ = expired}).pipeline().exec(), backend_error_code::timeout);
        EXPECT_TRUE((co_await executor.pipeline().exec()).empty());
        EXPECT_EQ(metrics->find("redis").count_, 0U);
        EXPECT_TRUE((co_await executor.multi().exec()).empty());
        EXPECT_EQ(metrics->find("redis").count_, 1U);
        co_return response::text("ok");
    });
    const auto result = app.dispatch(test_request::get("/batch"));
    EXPECT_EQ(result.body(), "ok");
}

TEST(Ruvia, redis_live_handler_deadline_bounds_registered_and_borrowed_commands) {
    using namespace ruvia;
    const auto port = test::backend_port("RUVIA_REDIS_COMMANDS_PORT");
    if (!port) {
        GTEST_SKIP() << "Set RUVIA_REDIS_COMMANDS_PORT";
    }
    const redis_config config{.port_ = *port, .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    test::check_backend_handler_deadline<redis_client>(
        config,
        [&config](test_app& app, const redis_client& client) {
        app.install(use_redis(config)).install(bind_client(client, "borrowed"));
    },
        [](const context& c, std::string_view alias, operation_options options) {
        return redis(c, alias).with_options(std::move(options)).exists("ruvia:deadline");
    });
}

TEST(Ruvia, redis_host_install_bind_and_error_contracts) {
    static_assert(std::is_nothrow_copy_constructible_v<ruvia::redis_error> && std::is_nothrow_move_constructible_v<ruvia::redis_error>);
    (void)ruvia::test::with_context(ruvia::test_request::get("/capabilities"), [](ruvia::context& c) -> ruvia::task<void> {
        try {
            (void)ruvia::redis(c);
            ADD_FAILURE() << "expected not_configured";
        } catch (const ruvia::redis_error& err) {
            EXPECT_EQ(err.code(), ruvia::backend_error_code::not_configured);
        }
        co_return;
    });
    ruvia::test_app cleared;
    cleared.install(ruvia::use_redis({.host_ = "127.0.0.1", .port_ = 6379, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}})).install(ruvia::clear_redis()).controller<contract_redis_install_controller>();
    const auto r0 = cleared.dispatch(ruvia::test_request::get("/contract-redis-install/default"));
    EXPECT_TRUE(r0.status() == ruvia::http_status::ok && r0.body() == "not_configured");
    scripted_redis_peer peer({"$10\r\nbound-pong\r\n"});
    ruvia::worker_pool pool({.worker_count_ = 1});
    auto loop = pool.worker(0);
    ruvia::redis_client client(loop, ruvia::test::redis_peer_config(peer.port()));
    pool.start();
    loop.submit(client.connect()).take_value().take_value();
    {
        ruvia::test_app app(loop);
        app.install(ruvia::bind_client(client, "borrowed")).controller<contract_redis_install_controller>();
        const auto r1 = app.dispatch(ruvia::test_request::get("/contract-redis-install/borrowed"));
        EXPECT_TRUE(r1.status() == ruvia::http_status::ok && r1.body() == "bound-pong");
    }
    loop.submit(client.shutdown()).take_value().take_value();
    pool.join();
    peer.join();
}

TEST(Ruvia, redis_direct_decoder_can_cancel_its_own_connection) {
    using namespace ruvia;
    for (const auto& [watched, foreign] : {std::pair{false, false}, std::pair{true, false}, std::pair{false, true}, std::pair{true, true}}) {
        std::vector<std::string> replies{foreign ? "*4\r\n:5\r\n:2\r\n:3\r\n:4\r\n" : "*4\r\n:1\r\n:2\r\n:3\r\n:4\r\n"};
        if (watched) {
            replies.insert(replies.begin(), "+OK\r\n");
        }
        two_pool_redis_peer peer(std::move(replies), {"+PONG\r\n"});
        decltype(auto) io = test::new_test_io_context();
        worker_attachment worker(io);
        redis_client client(worker.worker(), test::redis_peer_config(peer.port()));
        test::drive_backend_client(worker, client, [watched](redis_client& connected) -> task<void> {
            // The decoder default-constructs the hash on this worker.
            static thread_local std::optional<stop_source> stop;
            struct cancelling_hash final {
                std::size_t operator()(int key) const {
                    if (key == 5) {
                        // Publish the stop before returning from the decoder,
                        // without letting the worker run its queued callback.
                        std::thread sender([source = &*stop] {
                            source->request_stop();
                        });
                        sender.join();
                    } else if (key == 1) {
                        stop->request_stop();
                    }
                    return static_cast<std::size_t>(key);
                }
            };
            using result_type = std::unordered_map<int, int, cancelling_hash>;
            const auto redis = connected.executor().with_options({.stop_token_ = stop.emplace().token()});
            if (watched) {
                auto transaction = redis.in_watched_transaction("k", [](redis_watch_session& tx) -> task<void> {
                    (void)co_await tx.command<result_type>("HGETALL", "k");
                    ADD_FAILURE() << "Cancelled WATCH command delivered its reply";
                });
                co_await expect_redis_error(std::move(transaction), backend_error_code::cancelled);
            } else {
                co_await expect_redis_error(redis.command<result_type>("HGETALL", "k"), backend_error_code::cancelled);
            }
            stop.reset();
            co_await connected.executor().ping();
        });
        peer.stop();
        EXPECT_EQ(peer.scripts_[1].commands_, (std::vector<std::vector<std::string>>{{"PING"}}));
    }
}

TEST(Ruvia, redis_direct_allocation_failure_precedes_malformed_tail_and_retires_connection) {
    using namespace ruvia;
    struct failing_hash final {
        std::size_t operator()(int) const {
            throw std::bad_alloc();
        }
    };
    using result_type = std::unordered_map<int, int, failing_hash>;
    // Insertion of the first pair fails before the malformed second pair.
    two_pool_redis_peer peer({"*4\r\n:1\r\n:2\r\n?\r\n"}, {"+PONG\r\n"});
    decltype(auto) io = test::new_test_io_context();
    worker_attachment worker(io);
    redis_client client(worker.worker(), test::redis_peer_config(peer.port()));
    test::drive_backend_client(worker, client, [](redis_client& connected) -> task<void> {
        const auto redis = connected.executor();
        EXPECT_THROW((void)co_await redis.command<result_type>("HGETALL", "k"), std::bad_alloc);
        co_await redis.ping();
    });
    peer.stop();
    EXPECT_EQ(peer.scripts_[1].commands_, (std::vector<std::vector<std::string>>{{"PING"}}));
}

TEST(Ruvia, redis_transaction_queue_error_identifies_command_and_drains_execabort) {
    using namespace ruvia;
    for (const bool watched : {false, true}) {
        std::vector<std::string> replies{"+OK\r\n", "+QUEUED\r\n", "-ERR unknown command\r\n", "-EXECABORT discarded\r\n", "+PONG\r\n"};
        if (watched) {
            replies.insert(replies.begin(), "+OK\r\n");
        }
        (void)with_scripted_redis(std::move(replies), [watched](redis_client& client) -> task<void> {
            const auto redis = client.executor();
            constexpr std::string_view diagnostic = "redis transaction reply 1: ERR unknown command";
            if (watched) {
                auto transaction = redis.in_watched_transaction("k", [](redis_watch_session& tx) -> task<void> {
                    tx.queue().get("k").command("UNKNOWN");
                    co_return;
                });
                co_await expect_redis_error(std::move(transaction), backend_error_code::command_failed, diagnostic);
            } else {
                co_await expect_redis_error(redis.multi().get("k").command("UNKNOWN").exec(), backend_error_code::command_failed, diagnostic);
            }
            co_await redis.ping();
        });
    }
}

TEST(Ruvia, redis_unsolicited_transaction_replies_retire_before_followup_writes) {
    using namespace ruvia;
    for (const bool watched : {false, true}) {
        two_pool_redis_peer peer({watched ? "+OK\r\n+OK\r\n" : "+OK\r\n+QUEUED\r\n*1\r\n+OK\r\n"}, {"+PONG\r\n"});
        decltype(auto) io = test::new_test_io_context();
        worker_attachment worker(io);
        redis_client client(worker.worker(), test::redis_peer_config(peer.port()));
        test::drive_backend_client(worker, client, [watched](redis_client& connected) -> task<void> {
            const auto redis = connected.executor();
            if (watched) {
                auto transaction = redis.in_watched_transaction("k", [](redis_watch_session& tx) -> task<void> {
                    ADD_FAILURE() << "unsolicited WATCH input must reject the session before invoking user code";
                    co_await tx.discard();
                });
                co_await expect_redis_error(std::move(transaction), backend_error_code::protocol_error);
            } else {
                co_await expect_redis_error(redis.multi().set("k", "v").exec(), backend_error_code::protocol_error);
            }
            co_await redis.ping();
        });
        peer.stop();
        const std::vector<std::string> first = watched ? std::vector<std::string>{"WATCH", "k"} : std::vector<std::string>{"MULTI"};
        EXPECT_EQ(peer.scripts_[0].commands_, (std::vector<std::vector<std::string>>{first}));
        EXPECT_EQ(peer.scripts_[1].commands_, (std::vector<std::vector<std::string>>{{"PING"}}));
    }
}

TEST(Ruvia, redis_rejected_exec_retires_the_transaction_connection) {
    using namespace ruvia;
    struct scenario final {
        bool watched;
        const char* queued;
        const char* exec;
        backend_error_code expected;
    };
    constexpr scenario cases[]{
        {false, "+QUEUED\r\n", "-ERR unknown command 'EXEC'\r\n", backend_error_code::command_failed},
        {true, "+QUEUED\r\n", "-ERR unknown command 'EXEC'\r\n", backend_error_code::command_failed},
        // A null bulk string is not a WATCH conflict and must not trigger a retry.
        {true, "+QUEUED\r\n", "$-1\r\n", backend_error_code::protocol_error},
        // A queue rejection rules out both successful execution and a WATCH conflict.
        {false, "-ERR cannot queue command\r\n", "*1\r\n+OK\r\n", backend_error_code::protocol_error},
        {true, "-ERR cannot queue command\r\n", "*-1\r\n", backend_error_code::protocol_error},
    };
    for (const auto& [watched, queued, exec, expected] : cases) {
        std::vector<std::string> replies{"+OK\r\n", queued, exec};
        if (watched) {
            replies.insert(replies.begin(), "+OK\r\n");
        }
        two_pool_redis_peer peer(std::move(replies), {"+PONG\r\n"});
        decltype(auto) io = test::new_test_io_context();
        worker_attachment worker(io);
        redis_client client(worker.worker(), test::redis_peer_config(peer.port()));
        test::drive_backend_client(worker, client, [watched, expected](redis_client& connected) -> task<void> {
            const auto redis = connected.executor();
            const auto diagnostic = expected == backend_error_code::command_failed ? "unknown command" : "";
            if (watched) {
                auto transaction = redis.in_watched_transaction("k", [](redis_watch_session& tx) -> task<void> {
                    tx.queue().set("k", "v");
                    co_return;
                });
                co_await expect_redis_error(std::move(transaction), expected, diagnostic);
            } else {
                co_await expect_redis_error(redis.multi().set("k", "v").exec(), expected, diagnostic);
            }
            co_await redis.ping();
        });
        peer.stop();
        EXPECT_EQ(peer.scripts_[1].commands_, (std::vector<std::vector<std::string>>{{"PING"}}));
    }
}

TEST(Ruvia, redis_watched_transaction_joins_inflight_discard_before_classifying_connection) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    (void)with_scripted_redis({"+OK\r\n", "+OK\r\n", "+PONG\r\n"}, [](redis_client& connected) -> task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        task_group group(connected.worker());
        std::exception_ptr failure;
        try {
            EXPECT_FALSE(co_await redis.in_watched_transaction("k", [&group](redis_watch_session& tx) -> task<void> {
                group.spawn(tx.discard());
                co_return;
            }));
        } catch (...) {
            failure = std::current_exception();
        }
        co_await group.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        co_await redis.ping();
    });
}

TEST(Ruvia, redis_expired_watch_cleanup_preserves_callback_failure_and_retires_slot) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    two_pool_redis_peer peer({"+OK\r\n", "+OK\r\n", "+PONG\r\n"}, {"+PONG\r\n"});
    decltype(auto) io = test::new_test_io_context();
    worker_attachment worker(io);
    auto config = test::redis_peer_config(peer.port());
    config.command_timeout_ = 250ms;
    redis_client client(worker.worker(), config);
    test::drive_backend_client(worker, client, [](redis_client& connected) -> task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        auto transaction = redis.in_watched_transaction("k", [&connected](redis_watch_session&) -> task<void> {
            EXPECT_EQ(co_await sleep_for(connected.worker(), 250ms), sleep_status::elapsed);
            throw std::domain_error("callback failed");
        });
        EXPECT_THROW((void)co_await std::move(transaction), std::domain_error);
        co_await redis.ping();
    });
    peer.stop();
    EXPECT_EQ(peer.scripts_[0].commands_, (std::vector<std::vector<std::string>>{{"WATCH", "k"}}));
    EXPECT_EQ(peer.scripts_[1].commands_, (std::vector<std::vector<std::string>>{{"PING"}}));
}

TEST(Ruvia, redis_watch_foreign_stop_prevents_followup_writes_before_worker_dispatch) {
    using namespace ruvia;
    for (const bool queued : {false, true}) {
        const auto commands = with_scripted_redis({"+OK\r\n"}, [queued](redis_client& client) -> task<void> {
            stop_source stop;
            const auto redis = client.executor().with_options({.stop_token_ = stop.token()});
            auto transaction = redis.in_watched_transaction("k", [&stop, queued](redis_watch_session& tx) -> task<void> {
                // Publish cancellation from outside this worker without giving
                // its completion queue a turn before the next command.
                std::thread sender([&stop] {
                    stop.request_stop();
                });
                sender.join();
                if (queued) {
                    tx.queue().incr("k");
                } else {
                    (void)co_await tx.incr("k");
                }
            });
            co_await expect_redis_error(std::move(transaction), backend_error_code::cancelled);
        });
        EXPECT_EQ(commands, (std::vector<std::vector<std::string>>{{"WATCH", "k"}}));
    }
}

TEST(Ruvia, redis_watch_foreign_stop_after_discard_retires_lease_before_handoff) {
    using namespace ruvia;
    two_pool_redis_peer peer({"+OK\r\n", "+OK\r\n", "+PONG\r\n"}, {"+PONG\r\n"});
    decltype(auto) io = test::new_test_io_context();
    worker_attachment worker(io);
    redis_client client(worker.worker(), test::redis_peer_config(peer.port()));
    test::drive_backend_client(worker, client, [](redis_client& connected) -> task<void> {
        stop_source stop;
        const auto redis = connected.executor().with_options({.stop_token_ = stop.token()});
        auto transaction = redis.in_watched_transaction("k", [&stop](redis_watch_session& tx) -> task<void> {
            co_await tx.discard();
            std::thread sender([&stop] {
                stop.request_stop();
            });
            sender.join();
        });
        co_await expect_redis_error(std::move(transaction), backend_error_code::cancelled);
        co_await connected.executor().ping();
    });
    peer.stop();
    EXPECT_EQ(peer.scripts_[1].commands_, (std::vector<std::vector<std::string>>{{"PING"}}));
}

TEST(Ruvia, redis_watch_after_discard_observes_client_shutdown_with_an_override_token) {
    using namespace ruvia;
    (void)with_scripted_redis({"+OK\r\n", "+OK\r\n"}, [](redis_client& client) -> task<void> {
        stop_source user;
        const auto redis = client.executor().with_options({.stop_token_ = user.token()});
        auto transaction = redis.in_watched_transaction("k", [&client](redis_watch_session& tx) -> task<void> {
            co_await tx.discard();
            client.request_stop();
        });
        co_await expect_redis_error(std::move(transaction), backend_error_code::cancelled);
        EXPECT_FALSE(user.stop_requested());
    });
}

TEST(Ruvia, redis_watch_retry_observes_client_shutdown_with_an_override_token) {
    using namespace ruvia;
    using namespace std::chrono_literals;
    (void)with_scripted_redis({"+OK\r\n", "+OK\r\n", "+QUEUED\r\n", "*-1\r\n"}, [](redis_client& client) -> task<void> {
        stop_source user;
        const auto redis = client.executor().with_options({.stop_token_ = user.token()});
        auto transaction = redis.in_watched_transaction("k", [&client, &redis](redis_watch_session& tx) -> task<void> {
            tx.queue().incr("k");
            EXPECT_FALSE((co_await tx.exec()).has_value());
            client.request_stop();
            EXPECT_THROW((void)redis.subscription(), std::logic_error);
        }, {.max_retries_ = 1, .retry_delay_ = 2ms});
        co_await expect_redis_error(std::move(transaction), backend_error_code::cancelled);
        EXPECT_FALSE(user.stop_requested());
    });
}

TEST(Ruvia, redis_watched_transaction_lifecycle_faults_and_isolation) {
    using namespace std::chrono_literals;
    {
        decltype(auto) io = ruvia::test::new_test_io_context();
        ruvia::worker_attachment worker(io);
        scripted_redis_peer peer({"+OK\r\n", "$2\r\n10\r\n", "+OK\r\n", "+QUEUED\r\n", "*1\r\n+OK\r\n", "+OK\r\n", "$2\r\n11\r\n", "+OK\r\n", "+QUEUED\r\n", "*1\r\n:12\r\n", "+OK\r\n", "+OK\r\n", "+QUEUED\r\n", "*-1\r\n", "+OK\r\n", "+OK\r\n", "+QUEUED\r\n", "*-1\r\n", "+OK\r\n", "$2\r\n12\r\n", "+OK\r\n", "$5\r\nreuse\r\n", "+OK\r\n", "+OK\r\n", "+OK\r\n", "$2\r\nok\r\n", "+OK\r\n"});
        ruvia::redis_client client(worker.worker(), ruvia::test::redis_peer_config(peer.port()));
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            const auto redis = connected.executor().with_options({.timeout_ = 5s});
            EXPECT_TRUE(co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
                EXPECT_EQ(co_await tx.get("k"), "10");
                tx.queue().set("k", "11");
            }));
            EXPECT_EQ(co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<std::int64_t> {
                EXPECT_EQ(co_await tx.command<std::optional<std::string>>("GET", "k"), "11");
                tx.queue().incr("k");
                co_return std::int64_t{12};
            }),
                12);
            EXPECT_FALSE(co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
                tx.queue().set("k", "x");
                co_return;
            }));
            EXPECT_FALSE((co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<int> {
                tx.queue().set("k", "x");
                co_return 99;
            })).has_value());
            EXPECT_THROW((void)co_await redis.in_watched_transaction("k", [](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
                (void)co_await tx.get("k");
                tx.queue().set("k", "aborted");
                throw std::runtime_error("user abort");
            }),
                std::runtime_error);
            EXPECT_EQ(co_await redis.get("k"), "reuse");

            std::optional<ruvia::task<std::optional<std::string>>> esc_t, esc_u;
            std::optional<ruvia::task<ruvia::redis_value>> esc_r;
            (void)co_await redis.in_watched_transaction("k", [&](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
                esc_t.emplace(tx.get("k"));
                esc_r.emplace(tx.command("GET", "k"));
                esc_u.emplace(tx.command<std::optional<std::string>>("GET", "k"));
                co_return;
            });
            EXPECT_THROW((void)co_await std::move(*esc_t), std::logic_error);
            EXPECT_THROW((void)co_await std::move(*esc_r), std::logic_error);
            EXPECT_THROW((void)co_await std::move(*esc_u), std::logic_error);

            bool lane_conflict = false;
            (void)co_await redis.in_watched_transaction("k", [&](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
                peer.hold_next_reply();
                ruvia::task_group scope(connected.worker());
                scope.spawn([](ruvia::redis_watch_session& s) -> ruvia::task<void> {
                    EXPECT_EQ(co_await s.get("k"), "ok");
                }(tx));
                scope.spawn([](ruvia::redis_watch_session& s, bool& hit) -> ruvia::task<void> {
                    try {
                        (void)co_await s.get("k2");
                    } catch (const std::logic_error&) {
                        hit = true;
                    }
                }(tx, lane_conflict));
                peer.release_held_reply();
                co_await scope.join();
            });
            EXPECT_TRUE(lane_conflict);
        });
        peer.join();
    }

    bool second_read_rejected = false;
    const auto cmds = with_scripted_redis({"+OK\r\n", std::string{}}, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        co_await expect_redis_error(
            connected.executor().with_options({.timeout_ = 5s}).in_watched_transaction("k", [&](ruvia::redis_watch_session& tx) -> ruvia::task<void> {
            try {
                (void)co_await tx.get("k");
                ADD_FAILURE() << "expected io_error";
            } catch (const ruvia::redis_error&) {
            }
            try {
                (void)co_await tx.get("k2");
            } catch (const ruvia::redis_error& err) {
                second_read_rejected = err.code() == ruvia::backend_error_code::io_error;
            }
            tx.queue().set("k", "v");
        }),
            ruvia::backend_error_code::io_error);
    });
    EXPECT_TRUE(second_read_rejected && cmds == (std::vector<std::vector<std::string>>{{"WATCH", "k"}, {"GET", "k"}}));
}

}  // namespace redis_client_test
