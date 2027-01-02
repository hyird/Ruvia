#include "ruvia/redis_subscription.h"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "db/backend_peer_result.h"
#include "db/redis_client_test_support.h"
#include "db/redis_peer.h"
#include "redis_test_harness.h"
#include "ruvia/redis_client.h"
#include "ruvia/redis_executor.h"
#include "ruvia/redis_installer.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_pool.h"
#include "worker_task_fixture.h"

namespace redis_subscription_tests {
namespace {

using redis_client_test::expect_redis_error;
using ruvia::test::redis_bulk_reply;

[[nodiscard]] std::string push(std::string_view kind, std::string_view name, std::size_t count) {
    return "*3\r\n" + redis_bulk_reply(kind) + redis_bulk_reply(name) + ":" + std::to_string(count) + "\r\n";
}

enum class ping_policy : std::uint8_t {
    answer,
    ignore,
    malformed,
};

class pubsub_peer final {
public:
    explicit pubsub_peer(ping_policy ping = ping_policy::answer) :
        ping_(ping) {
        asio::co_spawn(io_, accept_loop(), [this](std::exception_ptr failure) {
            ruvia::test::check_backend_peer("Redis subscription accept", failure, !acceptor_.is_open());
        });
        thread_ = std::thread([this] {
            io_.run();
        });
    }

    ~pubsub_peer() {
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            for (auto& s : sessions_) {
                s->socket_.close(ignored);
            }
            unsubscribe_read_gate_.cancel();
            work_.reset();
        });
        thread_.join();
    }

    [[nodiscard]] ruvia::redis_config config(std::optional<std::chrono::milliseconds> ping_interval = std::nullopt) const {
        ruvia::redis_config cfg{.host_ = "127.0.0.1", .port_ = port_, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(5), .command_timeout_ = std::chrono::seconds(10)};
        if (ping_interval) {
            cfg.subscription_ping_interval_ = *ping_interval;
        }
        return cfg;
    }

    [[nodiscard]] std::size_t pings() const noexcept {
        return pings_.load();
    }
    void set_unsubscribe_gate(bool hold) {
        if (hold) {
            hold_after_unsubscribe_.store(true);
        } else {
            asio::post(io_, [this] {
                hold_after_unsubscribe_.store(false);
                unsubscribe_read_gate_.expires_at((asio::steady_timer::time_point::min)());
            });
        }
    }

private:
    struct session final {
        explicit session(asio::io_context& io) :
            socket_(io) {}
        asio::ip::tcp::socket socket_;
        std::set<std::string> channels_{}, patterns_{};
    };

    asio::awaitable<void> accept_loop() {
        for (;;) {
            auto s = std::make_shared<session>(io_);
            co_await acceptor_.async_accept(s->socket_, asio::use_awaitable);
            sessions_.push_back(s);
            asio::co_spawn(io_, serve(s), [this, s](std::exception_ptr failure) {
                ruvia::test::check_backend_peer("Redis subscription session", failure, !acceptor_.is_open());
                std::error_code ignored;
                s->socket_.close(ignored);
            });
        }
    }

    asio::awaitable<std::size_t> deliver(std::string_view ch, std::string_view payload) {
        std::size_t receivers = 0;
        for (std::size_t i = 0; i < sessions_.size(); ++i) {
            const auto t = sessions_[i];
            if (!t->socket_.is_open()) {
                continue;
            }
            // Unsubscribe may erase a pattern while the write is suspended.
            std::string frames;
            if (t->channels_.contains(std::string(ch))) {
                frames = "*3\r\n" + redis_bulk_reply("message") + redis_bulk_reply(ch) + redis_bulk_reply(payload);
                ++receivers;
            }
            for (const auto& pat : t->patterns_) {
                if ((!pat.empty() && pat.back() == '*') ? ch.starts_with(std::string_view(pat).substr(0, pat.size() - 1)) : pat == ch) {
                    frames += "*4\r\n" + redis_bulk_reply("pmessage") + redis_bulk_reply(pat) + redis_bulk_reply(ch) + redis_bulk_reply(payload);
                    ++receivers;
                }
            }
            if (!frames.empty()) {
                co_await asio::async_write(t->socket_, asio::buffer(frames), asio::use_awaitable);
            }
        }
        co_return receivers;
    }

    asio::awaitable<void> serve(std::shared_ptr<session> cur) {
        ruvia::test::redis_command_reader reader;
        try {
            while (cur->socket_.is_open()) {
                const auto args = co_await reader.read(cur->socket_);
                const auto& cmd = args.front();
                std::string reply;
                bool close_after = false;
                if (cmd == "SELECT" || cmd == "AUTH") {
                    reply = "+OK\r\n";
                } else if (cmd == "PUBLISH") {
                    reply = ":" + std::to_string(co_await deliver(args.at(1), args.at(2))) + "\r\n";
                } else if (cmd == "SUBSCRIBE" || cmd == "PSUBSCRIBE") {
                    const bool pat = cmd == "PSUBSCRIBE";
                    for (std::size_t i = 1; i < args.size(); ++i) {
                        const auto& n = args[i];
                        if (n == "unanswered") {
                            continue;
                        }
                        if (n == "denied" || n == "malformed") {
                            reply += n == "denied" ? "-NOPERM no permissions\r\n" : ("*2\r\n" + redis_bulk_reply("subscribe") + redis_bulk_reply(n));
                            continue;
                        }
                        if (n == "nested-error") {
                            reply += "*3\r\n+message\r\n+nested-error\r\n-ERR invalid payload\r\n";
                            continue;
                        }
                        if (n == "unordered") {
                            reply += "~3\r\n+subscribe\r\n+unordered\r\n:1\r\n";
                            continue;
                        }
                        if (n == "nil-name" || n == "zero-count" || n == "negative-count") {
                            reply += "*3\r\n" + redis_bulk_reply(pat ? "psubscribe" : "subscribe");
                            reply += n == "nil-name" ? "$-1\r\n" : redis_bulk_reply(n);
                            reply += n == "nil-name" ? ":1\r\n" : (n == "zero-count" ? ":0\r\n" : ":-1\r\n");
                            continue;
                        }
                        (pat ? cur->patterns_ : cur->channels_).insert(n);
                        reply += push(pat ? "psubscribe" : "subscribe", n, cur->channels_.size() + cur->patterns_.size());
                        close_after |= n == "close";
                    }
                } else if (cmd == "UNSUBSCRIBE" || cmd == "PUNSUBSCRIBE") {
                    const bool pat = cmd == "PUNSUBSCRIBE";
                    auto& names = pat ? cur->patterns_ : cur->channels_;
                    const auto kind = pat ? "punsubscribe" : "unsubscribe";
                    if (args.size() == 1 && names.empty()) {
                        reply = "*3\r\n" + redis_bulk_reply(kind) + "$-1\r\n:" + std::to_string(cur->channels_.size() + cur->patterns_.size()) + "\r\n";
                    } else if (args.size() == 1) {
                        while (!names.empty()) {
                            const auto n = *names.begin();
                            names.erase(names.begin());
                            reply += push(kind, n, cur->channels_.size() + cur->patterns_.size());
                        }
                    } else {
                        for (std::size_t i = 1; i < args.size(); ++i) {
                            names.erase(args[i]);
                            reply += push(kind, args[i], cur->channels_.size() + cur->patterns_.size());
                        }
                    }
                } else if (cmd == "PING") {
                    ++pings_;
                    if (ping_ == ping_policy::ignore) {
                        continue;
                    }
                    if (ping_ == ping_policy::malformed) {
                        reply = redis_bulk_reply("PONG") + push("subscribe", "quiet", 1);
                    } else {
                        reply = (cur->channels_.empty() && cur->patterns_.empty()) ? "+PONG\r\n" : ("*2\r\n" + redis_bulk_reply("pong") + redis_bulk_reply(""));
                    }
                } else {
                    reply = "-ERR unknown command\r\n";
                }
                co_await asio::async_write(cur->socket_, asio::buffer(reply), asio::use_awaitable);
                if ((cmd == "UNSUBSCRIBE" || cmd == "PUNSUBSCRIBE") && hold_after_unsubscribe_.load()) {
                    unsubscribe_read_gate_.expires_at((asio::steady_timer::time_point::max)());
                    std::error_code ec;
                    co_await unsubscribe_read_gate_.async_wait(asio::redirect_error(asio::use_awaitable, ec));
                    if (ec && ec != asio::error::operation_aborted) {
                        throw std::system_error(ec, "waiting for Redis unsubscribe gate");
                    }
                }
                if (close_after) {
                    break;
                }
            }
        } catch (const std::system_error& error) {
            if (!ruvia::test::backend_peer_disconnected(error.code(), !acceptor_.is_open())) {
                throw;
            }
        }
    }

    const ping_policy ping_;
    std::atomic<std::size_t> pings_{0};
    std::atomic<bool> hold_after_unsubscribe_{false};
    asio::io_context io_;
    asio::steady_timer unsubscribe_read_gate_{io_};
    asio::ip::tcp::acceptor acceptor_{io_, {asio::ip::tcp::v4(), 0}};
    std::uint16_t port_{acceptor_.local_endpoint().port()};
    std::vector<std::shared_ptr<session>> sessions_{};
    asio::executor_work_guard<asio::io_context::executor_type> work_{asio::make_work_guard(io_)};
    std::thread thread_;
};

ruvia::task<void> expect_conf(ruvia::redis_subscription& sub, ruvia::redis_pubsub_confirmation_kind kind, std::optional<std::string_view> name, std::int64_t count) {
    const auto ev = co_await sub.read();
    const auto* c = ev ? ev->confirmation() : nullptr;
    EXPECT_TRUE(c != nullptr && c->kind() == kind && c->name() == name && c->subscription_count() == count);
}

ruvia::task<void> expect_msg(ruvia::redis_subscription& sub, std::string_view ch, std::optional<std::string_view> pat, std::string_view payload) {
    const auto ev = co_await sub.read();
    const auto* m = ev ? ev->message() : nullptr;
    EXPECT_TRUE(m != nullptr && m->channel() == ch && m->pattern() == pat && m->payload() == payload);
}

template <typename fn_type>
void run_pubsub(fn_type&& fn, ping_policy ping = ping_policy::answer, std::optional<std::chrono::milliseconds> ping_interval = std::nullopt) {
    pubsub_peer peer(ping);
    redis_client_test::run_redis_on_pool(peer.config(ping_interval), [&](ruvia::redis_client& client) {
        return [](ruvia::redis_client& c, pubsub_peer& p, fn_type& body) -> ruvia::task<void> {
            co_await c.connect();
            co_await body(c, p);
            co_await c.shutdown();
        }(client, peer, fn);
    });
}

}  // namespace

TEST(Ruvia, redis_subscription_wire_order_empty_names_and_error_recovery) {
    using namespace std::string_view_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    run_pubsub([](ruvia::redis_client& client, pubsub_peer&) -> ruvia::task<void> {
        const auto redis = client.executor();
        auto sub = redis.subscription();
        EXPECT_THROW((void)co_await sub.read(), std::logic_error);
        co_await sub.subscribe("news", "bin\0ary"sv);
        co_await sub.psubscribe("news*");
        co_await expect_conf(sub, subscribed, "news"sv, 1);
        co_await expect_conf(sub, subscribed, "bin\0ary"sv, 2);
        co_await expect_conf(sub, pattern_subscribed, "news*"sv, 3);
        EXPECT_EQ(co_await redis.publish("news", "pay\0load"sv), 2);
        co_await expect_msg(sub, "news", std::nullopt, "pay\0load"sv);
        co_await expect_msg(sub, "news", "news*"sv, "pay\0load"sv);
        const auto counts = co_await redis.pipeline().publish("nobody", "x").publish("newsroom", "y").exec();
        EXPECT_TRUE(counts.size() == 2U && counts[0].integer() == 0 && counts[1].integer() == 1);
        co_await expect_msg(sub, "newsroom", "news*"sv, "y");
        co_await sub.unsubscribe("news");
        co_await expect_conf(sub, unsubscribed, "news"sv, 2);
        co_await sub.punsubscribe();
        co_await expect_conf(sub, pattern_unsubscribed, "news*"sv, 1);
        co_await sub.punsubscribe();
        co_await expect_conf(sub, pattern_unsubscribed, std::nullopt, 1);
        EXPECT_THROW((void)sub.subscribe({}), std::invalid_argument);
    });
    run_pubsub([](ruvia::redis_client& client, pubsub_peer&) -> ruvia::task<void> {
        const auto redis = client.executor();
        auto sub = redis.subscription();
        co_await sub.subscribe("");
        co_await sub.psubscribe("");
        co_await expect_conf(sub, subscribed, ""sv, 1);
        co_await expect_conf(sub, pattern_subscribed, ""sv, 2);
        EXPECT_EQ(co_await redis.publish("", "a\0b"sv), 2);
        co_await expect_msg(sub, "", std::nullopt, "a\0b"sv);
        co_await expect_msg(sub, "", ""sv, "a\0b"sv);
        for (const bool pat : {false, true}) {
            for (const bool named : {true, false}) {
                if (pat) {
                    named ? co_await sub.punsubscribe("") : co_await sub.punsubscribe();
                } else {
                    named ? co_await sub.unsubscribe("") : co_await sub.unsubscribe();
                }
                co_await expect_conf(sub, pat ? pattern_unsubscribed : unsubscribed, named ? std::optional<std::string_view>(""sv) : std::nullopt, pat ? 0 : 1);
            }
        }
        auto sub2 = redis.subscription();
        const std::string allowed(64 * 1024, 'a');
        co_await sub2.subscribe("denied", allowed);
        co_await expect_redis_error(sub2.read(), ruvia::backend_error_code::command_failed);
        co_await expect_conf(sub2, subscribed, std::string_view(allowed), 1);
        EXPECT_EQ(co_await redis.publish(allowed, "still open"), 1);
        co_await expect_msg(sub2, allowed, std::nullopt, "still open");
    });
}

TEST(Ruvia, redis_subscription_terminal_faults_and_read_options) {
    using namespace std::chrono_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    run_pubsub([](ruvia::redis_client& c, pubsub_peer&) -> ruvia::task<void> {
        auto s1 = c.executor().subscription();
        co_await s1.subscribe("close");
        co_await expect_conf(s1, subscribed, "close", 1);
        co_await expect_redis_error(s1.read(), ruvia::backend_error_code::io_error);
        EXPECT_FALSE((co_await s1.read()).has_value());
        co_await expect_redis_error(s1.subscribe("close"), ruvia::backend_error_code::closing);

        for (const std::string_view channel : {"malformed", "unordered", "nested-error", "nil-name", "zero-count", "negative-count"}) {
            auto s2 = c.executor().subscription();
            if (channel == "zero-count") {
                co_await s2.psubscribe(channel);
            } else {
                co_await s2.subscribe(channel);
            }
            co_await expect_redis_error(s2.read(), ruvia::backend_error_code::protocol_error);
            EXPECT_FALSE((co_await s2.read()).has_value());
        }

        auto s3 = c.executor().with_options({.timeout_ = 150ms}).subscription();
        co_await s3.subscribe("silent");
        co_await expect_conf(s3, subscribed, "silent", 1);
        co_await expect_redis_error(s3.read(), ruvia::backend_error_code::timeout);
        EXPECT_FALSE((co_await s3.read()).has_value());

        auto s4 = c.executor().with_options({.timeout_ = 2s}).subscription();
        co_await s4.subscribe("first", "second");
        co_await expect_conf(s4, subscribed, "first", 1);
        co_await expect_redis_error(s4.read({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now())}), ruvia::backend_error_code::timeout);
        EXPECT_FALSE((co_await s4.read()).has_value());
        for (const bool cancel : {false, true}) {
            auto sub = c.executor().subscription();
            co_await sub.subscribe("silent");
            ruvia::stop_source stopped, stop;
            stopped.request_stop();
            co_await expect_redis_error(sub.read({.stop_token_ = stopped.token()}), ruvia::backend_error_code::cancelled);
            EXPECT_THROW((void)sub.read({.timeout_ = 0ms}), std::invalid_argument);
            co_await expect_conf(sub, subscribed, "silent", 1);
            ruvia::task_group stopper(c.worker());
            ruvia::operation_options op{.timeout_ = 30ms};
            if (cancel) {
                op = {.stop_token_ = stop.token()};
                stopper.spawn([](ruvia::worker_ref w, ruvia::stop_source& src) -> ruvia::task<void> {
                    (void)co_await ruvia::sleep_for(w, 30ms);
                    src.request_stop();
                }(c.worker(), stop));
            }
            co_await expect_redis_error(sub.read(std::move(op)), cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout);
            co_await stopper.join();
            EXPECT_FALSE((co_await sub.read()).has_value());
        }
    });
}

TEST(Ruvia, redis_subscription_host_shutdown_joins_pending_read_and_preserves_event_views) {
    pubsub_peer peer;
    ruvia::worker_capability_catalog catalog;
    catalog.install(ruvia::use_redis(peer.config()));
    ruvia::test::run_on_loop([&catalog](const ruvia::worker_ref& worker) -> ruvia::task<void> {
        ruvia::worker_capability_runtime runtime(worker, catalog.compile());
        co_await runtime.start();
        auto sub = ruvia::redis(runtime).subscription();
        co_await sub.subscribe("silent");
        co_await expect_conf(sub, ruvia::redis_pubsub_confirmation_kind::subscribed, "silent", 1);

        auto retained = ruvia::redis(runtime).subscription();
        constexpr std::string_view channel = "retained-confirmation-across-shutdown";
        co_await retained.subscribe(channel);
        const auto event = co_await retained.read();

        ruvia::task_group readers(worker);
        bool ended = false;
        readers.spawn([](ruvia::redis_subscription& subscription, bool& eof) -> ruvia::task<void> {
            eof = !(co_await subscription.read()).has_value();
        }(sub, ended));
        runtime.close_now();
        co_await runtime.stop();
        co_await readers.join();
        EXPECT_TRUE(ended);
        EXPECT_THROW((void)sub.read(), std::logic_error);
        const auto* confirmation = event ? event->confirmation() : nullptr;
        EXPECT_TRUE(confirmation != nullptr && confirmation->name() == channel);
    });
}

TEST(Ruvia, redis_subscription_read_rechecks_stoppable_token_before_consuming_reply) {
    run_pubsub([](ruvia::redis_client& client, pubsub_peer&) -> ruvia::task<void> {
        std::optional<ruvia::stop_source> source(std::in_place);
        auto sub = client.executor().with_options({.stop_token_ = source->token()}).subscription();
        co_await sub.subscribe("silent");
        auto read = sub.read();
        source.reset();
        EXPECT_THROW((void)co_await std::move(read), std::invalid_argument);
        const auto event = co_await sub.read({.timeout_ = std::chrono::seconds(2)});
        const auto* confirmation = event ? event->confirmation() : nullptr;
        EXPECT_TRUE(confirmation && confirmation->name() == "silent");
    });
}

TEST(Ruvia, redis_subscription_bound_stop_also_cancelling_read_ends_stream) {
    run_pubsub([](ruvia::redis_client& client, pubsub_peer&) -> ruvia::task<void> {
        ruvia::stop_source stop;
        auto sub = client.executor().with_options({.stop_token_ = stop.token()}).subscription();
        co_await sub.subscribe("silent");
        co_await expect_conf(sub, ruvia::redis_pubsub_confirmation_kind::subscribed, "silent", 1);
        ruvia::task_group readers(client.worker());
        const auto read = [&sub, &stop]() -> ruvia::task<void> {
            EXPECT_FALSE((co_await sub.read({.stop_token_ = stop.token()})).has_value());
        };
        readers.spawn(read());
        stop.request_stop();
        co_await readers.join();
        co_await expect_redis_error(sub.unsubscribe(), ruvia::backend_error_code::cancelled);
    });
}

TEST(Ruvia, redis_subscription_foreign_stop_ends_stream_before_worker_dispatch) {
    run_pubsub([](ruvia::redis_client& client, pubsub_peer&) -> ruvia::task<void> {
        ruvia::stop_source stop;
        auto sub = client.executor().with_options({.stop_token_ = stop.token()}).subscription();
        co_await sub.subscribe("silent");
        co_await expect_conf(sub, ruvia::redis_pubsub_confirmation_kind::subscribed, "silent", 1);
        auto read = sub.read({.timeout_ = ruvia::operation_timeout(std::chrono::steady_clock::now())});
        std::thread sender([&stop] {
            stop.request_stop();
        });
        sender.join();
        // The stream has ended, so even a cold read with an expired deadline
        // must see EOF rather than starting a new operation and timing out.
        EXPECT_FALSE((co_await std::move(read)).has_value());
        co_await expect_redis_error(sub.unsubscribe(), ruvia::backend_error_code::cancelled);
    });
}

TEST(Ruvia, redis_subscription_cancellation_abort_and_shutdown_lifecycle) {
    using namespace std::chrono_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    for (const bool client_stop : {false, true}) {
        pubsub_peer peer;
        ruvia::worker_pool pool({.worker_count_ = 1});
        ruvia::redis_client client(pool.worker(0), peer.config());
        ruvia::stop_source stop;
        std::promise<void> ready;
        auto started = ready.get_future();
        pool.start();
        auto op = pool.worker(0).submit([](ruvia::redis_client& c, bool cs, ruvia::stop_token tok, std::promise<void> r) -> ruvia::task<void> {
            co_await c.connect();
            auto sub = (cs ? c.executor() : c.executor().with_options({.stop_token_ = std::move(tok)})).subscription();
            co_await sub.subscribe("silent");
            co_await expect_conf(sub, subscribed, "silent", 1);
            r.set_value();
            EXPECT_FALSE((co_await sub.read()).has_value());
            if (!cs) {
                co_await expect_redis_error(sub.subscribe("silent"), ruvia::backend_error_code::cancelled);
            }
            co_await c.shutdown();
        }(client, client_stop, stop.token(), std::move(ready)))
                      .take_value();
        started.wait();
        client_stop ? (void)client.request_stop() : (void)stop.request_stop();
        std::move(op).take_value();
        pool.request_stop();
        pool.join();
    }
    run_pubsub([](ruvia::redis_client& c, pubsub_peer&) -> ruvia::task<void> {
        auto sub = c.executor().subscription();
        co_await sub.subscribe("silent");
        co_await expect_conf(sub, subscribed, "silent", 1);
        bool ended = false, rejected = false;
        ruvia::task_group scope(c.worker());
        scope.spawn([](ruvia::redis_subscription& s, bool& e) -> ruvia::task<void> {
            e = !(co_await s.read()).has_value();
        }(sub, ended));
        scope.spawn([](ruvia::redis_subscription& s, bool& r) -> ruvia::task<void> {
            try {
                (void)co_await s.read();
            } catch (const std::logic_error&) {
                r = true;
            }
            s.abort();
        }(sub, rejected));
        co_await scope.join();
        EXPECT_TRUE(rejected && ended);
    });
    {
        pubsub_peer peer;
        ruvia::worker_pool pool({.worker_count_ = 1});
        std::optional<ruvia::redis_client> client;
        client.emplace(pool.worker(0), peer.config(100ms));
        pool.start();
        pool.worker(0).submit([](std::optional<ruvia::redis_client>& c) -> ruvia::task<void> {
            co_await c->connect();
            auto retained = c->executor().subscription();
            co_await retained.subscribe("events");
            co_await expect_conf(retained, subscribed, "events", 1);
            co_await c->shutdown();
            c.reset();
            retained.abort();
            EXPECT_THROW((void)co_await retained.read(), std::logic_error);
            EXPECT_THROW((void)retained.subscribe("other"), std::logic_error);
        }(client))
            .take_value()
            .take_value();
        pool.request_stop();
        pool.join();
    }
    ruvia::redis_script script("return ARGV[1]");
    EXPECT_TRUE(!script.empty() && static_cast<bool>(script) && script.body() == "return ARGV[1]" && script.sha1().size() == 40U);
    const ruvia::redis_script moved(std::move(script));
    EXPECT_TRUE(!moved.empty() && script.empty() && !static_cast<bool>(script));
    EXPECT_THROW((void)script.body(), std::logic_error);
    EXPECT_THROW((void)script.sha1(), std::logic_error);
    (void)redis_client_test::with_scripted_redis({"+PONG\r\n"}, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto r = connected.executor().with_options({.timeout_ = 5s});
        EXPECT_THROW((void)r.eval_script(script), std::logic_error);
        std::optional<ruvia::task<void>> esub;
        std::optional<ruvia::task<std::optional<ruvia::redis_pubsub_event>>> eread;
        {
            auto sub = r.subscription();
            esub.emplace(sub.subscribe("events"));
            eread.emplace(sub.read());
        }
        EXPECT_THROW((void)co_await std::move(*esub), std::logic_error);
        EXPECT_THROW((void)co_await std::move(*eread), std::logic_error);
        co_await r.ping();
    });
}

TEST(Ruvia, redis_subscription_read_requires_a_completed_subscribe_write) {
    using namespace std::chrono_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    for (const bool pat : {false, true}) {
        run_pubsub([pat](ruvia::redis_client& c, pubsub_peer& peer) -> ruvia::task<void> {
            peer.set_unsubscribe_gate(true);
            auto sub = c.executor().with_options({.timeout_ = 10s}).subscription();
            pat ? co_await sub.punsubscribe() : co_await sub.unsubscribe();
            ruvia::stop_source stopped;
            stopped.request_stop();
            EXPECT_THROW((void)co_await sub.read({.stop_token_ = stopped.token()}), std::logic_error);
            const std::string name(8 * 1024 * 1024, 'x');
            bool written = false;
            ruvia::task_group writer(c.worker());
            writer.spawn([](ruvia::task<void> w, bool& done) -> ruvia::task<void> {
                co_await std::move(w);
                done = true;
            }(pat ? sub.psubscribe(name) : sub.subscribe(name), written));
            EXPECT_FALSE(written);
            EXPECT_THROW((void)co_await sub.read({.stop_token_ = stopped.token()}), std::logic_error);
            peer.set_unsubscribe_gate(false);
            co_await writer.join();
            co_await expect_conf(sub, pat ? pattern_unsubscribed : unsubscribed, std::nullopt, 0);
            co_await expect_conf(sub, pat ? pattern_subscribed : subscribed, name, 1);
        });
    }
}

TEST(Ruvia, redis_subscription_idle_probes) {
    using namespace std::chrono_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    static constexpr auto interval = 100ms;
    static constexpr auto bound = 5s;
    run_pubsub(
        [](ruvia::redis_client& c, pubsub_peer&) -> ruvia::task<void> {
        auto sub = c.executor().with_options({.timeout_ = bound}).subscription();
        co_await sub.subscribe("quiet");
        co_await expect_conf(sub, subscribed, "quiet", 1);
        co_await expect_redis_error(sub.read(), ruvia::backend_error_code::protocol_error);
        EXPECT_FALSE((co_await sub.read()).has_value());
    },
        ping_policy::malformed, interval);
    for (const bool ignored : {true, false}) {
        run_pubsub(
            [ignored](ruvia::redis_client& c, pubsub_peer& p) -> ruvia::task<void> {
            auto sub = c.executor().with_options({.timeout_ = bound}).subscription();
            co_await sub.subscribe(ignored ? "silent" : "unanswered");
            if (ignored) {
                co_await expect_conf(sub, subscribed, "silent", 1);
            }
            const auto t0 = std::chrono::steady_clock::now();
            co_await expect_redis_error(sub.read(), ruvia::backend_error_code::timeout);
            const auto dt = std::chrono::steady_clock::now() - t0;
            EXPECT_TRUE(dt >= 2 * interval && dt < bound / 2 && p.pings() == (ignored ? 1U : 0U) && !(co_await sub.read()).has_value());
        },
            ignored ? ping_policy::ignore : ping_policy::answer, interval);
    }
    run_pubsub(
        [](ruvia::redis_client& c, pubsub_peer& p) -> ruvia::task<void> {
        auto sub = c.executor().with_options({.timeout_ = bound}).subscription();
        co_await sub.subscribe("quiet");
        co_await expect_conf(sub, subscribed, "quiet", 1);
        std::optional<std::string> payload;
        ruvia::task_group scope(c.worker());
        scope.spawn([](ruvia::redis_subscription& s, std::optional<std::string>& out) -> ruvia::task<void> {
            if (const auto ev = co_await s.read(); ev && ev->message()) {
                out.emplace(ev->message()->payload());
            }
        }(sub, payload));
        scope.spawn([](ruvia::redis_executor ex, ruvia::worker_ref w) -> ruvia::task<void> {
            (void)co_await ruvia::sleep_for(w, 5 * interval);
            EXPECT_EQ(co_await ex.publish("quiet", "late"), 1);
        }(c.executor(), c.worker()));
        co_await scope.join();
        EXPECT_TRUE(payload == "late" && p.pings() >= 2U);
    },
        ping_policy::answer, interval);
    run_pubsub(
        [](ruvia::redis_client& c, pubsub_peer& p) -> ruvia::task<void> {
        auto sub = c.executor().with_options({.timeout_ = 4 * interval}).subscription();
        co_await sub.subscribe("quiet");
        co_await expect_conf(sub, subscribed, "quiet", 1);
        co_await sub.unsubscribe();
        co_await expect_conf(sub, unsubscribed, "quiet", 0);
        const auto t0 = std::chrono::steady_clock::now();
        co_await expect_redis_error(sub.read(), ruvia::backend_error_code::timeout);
        EXPECT_TRUE(std::chrono::steady_clock::now() - t0 >= 4 * interval && p.pings() >= 2U);
    },
        ping_policy::answer, interval);
}

TEST(Ruvia, redis_subscription_live_events_and_cancellation_against_live_redis) {
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    redis_client_test::with_live_redis_commands([](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto redis = client.executor().with_options({.timeout_ = 2s});
        auto sub = redis.subscription();
        const auto ch = ruvia::test::isolated_name("ruvia:ps:news:\0d"sv), news = ruvia::test::isolated_name("ruvia:ps:news:*"sv), notes = ruvia::test::isolated_name("ruvia:ps:[mn]otes:?"sv), notes_ch = ruvia::test::isolated_name("ruvia:ps:notes:a"sv);
        constexpr auto bin = "pay\0load\r\n\xff"sv;
        co_await sub.subscribe(ch, ch, "");
        co_await sub.psubscribe(news, notes);
        co_await expect_conf(sub, subscribed, ch, 1);
        co_await expect_conf(sub, subscribed, ch, 1);
        co_await expect_conf(sub, subscribed, ""sv, 2);
        co_await expect_conf(sub, pattern_subscribed, news, 3);
        co_await expect_conf(sub, pattern_subscribed, notes, 4);
        EXPECT_EQ(co_await redis.publish(ch, bin), 2);
        co_await expect_msg(sub, ch, std::nullopt, bin);
        co_await expect_msg(sub, ch, news, bin);
        EXPECT_EQ(co_await redis.publish("", ""), 1);
        co_await expect_msg(sub, "", std::nullopt, "");
        co_await sub.unsubscribe(ch, "");
        co_await expect_conf(sub, unsubscribed, ch, 3);
        co_await expect_conf(sub, unsubscribed, ""sv, 2);
        co_await sub.unsubscribe();
        co_await expect_conf(sub, unsubscribed, std::nullopt, 2);
        EXPECT_EQ(co_await redis.publish(ch, bin), 1);
        co_await expect_msg(sub, ch, news, bin);
        co_await sub.punsubscribe(news);
        co_await expect_conf(sub, pattern_unsubscribed, news, 1);
        EXPECT_EQ(co_await redis.publish(notes_ch, bin), 1);
        co_await expect_msg(sub, notes_ch, notes, bin);
        co_await sub.punsubscribe();
        co_await expect_conf(sub, pattern_unsubscribed, notes, 0);
        co_await sub.punsubscribe();
        co_await expect_conf(sub, pattern_unsubscribed, std::nullopt, 0);
        co_await sub.subscribe(ch);
        co_await expect_conf(sub, subscribed, ch, 1);
        EXPECT_EQ(co_await redis.publish(ch, bin), 1);
        co_await expect_msg(sub, ch, std::nullopt, bin);

        const auto cch = ruvia::test::isolated_name("ruvia:ps:cancel"sv);
        auto sub2 = redis.subscription();
        co_await sub2.subscribe(cch);
        ruvia::stop_source stopped, inflight;
        stopped.request_stop();
        co_await expect_redis_error(sub2.read({.stop_token_ = stopped.token()}), ruvia::backend_error_code::cancelled);
        co_await expect_conf(sub2, subscribed, cch, 1);
        ruvia::task_group waiting(client.worker());
        waiting.spawn([](ruvia::redis_subscription& s, ruvia::stop_token tok) -> ruvia::task<void> {
            co_await expect_redis_error(s.read({.stop_token_ = std::move(tok)}), ruvia::backend_error_code::cancelled);
        }(sub2, inflight.token()));
        inflight.request_stop();
        co_await waiting.join();
        EXPECT_FALSE((co_await sub2.read()).has_value());
        const auto dl = std::chrono::steady_clock::now() + 1s;
        auto recv = co_await redis.publish(cch, "retired");
        while (recv != 0 && std::chrono::steady_clock::now() < dl) {
            (void)co_await ruvia::sleep_for(client.worker(), 5ms);
            recv = co_await redis.publish(cch, "retired");
        }
        EXPECT_EQ(recv, 0);
        auto rep = redis.subscription();
        co_await rep.subscribe(cch);
        co_await expect_conf(rep, subscribed, cch, 1);
        EXPECT_EQ(co_await redis.publish(cch, "fresh"), 1);
        co_await expect_msg(rep, cch, std::nullopt, "fresh");
    });
}

}  // namespace redis_subscription_tests
