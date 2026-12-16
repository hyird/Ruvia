#include "ruvia/redis_subscription.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <future>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/error.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/redirect_error.hpp>
#include <asio/steady_timer.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/use_future.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "redis_test_harness.h"
#include "ruvia/redis_executor.h"
#include "ruvia/stop_token.h"
#include "ruvia/task_group.h"
#include "ruvia/worker_pool.h"
#include "web/db/redis_client_test_support.h"
#include "web/db/redis_peer.h"
#include "worker_task_fixture.h"

namespace redis_subscription_tests {

using ruvia::test::redis_bulk_reply;

[[nodiscard]] std::string push(std::string_view kind, std::string_view name, std::size_t count) {
    return "*3\r\n" + redis_bulk_reply(kind) + redis_bulk_reply(name) + ":" + std::string(std::to_string(count)) + "\r\n";
}

// Whether the peer answers PING: a deaf peer still receives and counts it.
enum class ping_policy : bool { answer,
    ignore };

// Deterministic RESP Pub/Sub peer. Every session runs on the peer's own
// thread; PUBLISH from any session fans out to the sessions subscribed to the
// channel or to a matching "prefix*" pattern and replies with that count.
// PING is answered like Redis: ["pong", ""] while subscribed, +PONG otherwise.
class pubsub_peer final {
public:
    explicit pubsub_peer(ping_policy ping = ping_policy::answer) :
        ping_(ping),
        acceptor_(io_, {asio::ip::tcp::v4(), 0}),
        port_(acceptor_.local_endpoint().port()),
        work_(asio::make_work_guard(io_)),
        done_(asio::co_spawn(io_, accept_loop(), asio::use_future)),
        thread_([this] {
            io_.run();
        }) {}

    ~pubsub_peer() {
        asio::post(io_, [this] {
            std::error_code ignored;
            acceptor_.close(ignored);
            for (auto& session : sessions_) {
                session->socket_.close(ignored);
            }
            unsubscribe_read_gate_.cancel();
            work_.reset();
        });
        thread_.join();
        try {
            done_.get();
        } catch (const std::system_error&) {
        }
    }

    [[nodiscard]] ruvia::redis_config config() const {
        return {.host_ = "127.0.0.1", .port_ = port_, .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1, .connect_timeout_ = std::chrono::seconds(2), .command_timeout_ = std::chrono::seconds(2)};
    }

    [[nodiscard]] std::size_t pings() const noexcept {
        return pings_.load();
    }

    // Gate the next command's read on a connection that has just unsubscribed.
    // Updating the expiry also handles release before the peer enters the wait.
    void hold_reads_after_unsubscribe() {
        asio::post(io_, [this] {
            unsubscribe_read_gate_.expires_at(asio::steady_timer::time_point::max());
        });
    }

    void release_reads_after_unsubscribe() {
        asio::post(io_, [this] {
            unsubscribe_read_gate_.expires_at(asio::steady_timer::time_point::min());
        });
    }

private:
    struct session final {
        explicit session(asio::io_context& io) :
            socket_(io) {}

        asio::ip::tcp::socket socket_;
        std::set<std::string> channels_{};
        std::set<std::string> patterns_{};
    };

    asio::awaitable<void> accept_loop() {
        for (;;) {
            auto current = std::make_shared<session>(io_);
            co_await acceptor_.async_accept(current->socket_, asio::use_awaitable);
            sessions_.push_back(current);
            asio::co_spawn(io_, serve(current), asio::detached);
        }
    }

    static bool matches(std::string_view pattern, std::string_view channel) {
        if (!pattern.empty() && pattern.back() == '*') {
            return channel.starts_with(pattern.substr(0, pattern.size() - 1));
        }
        return pattern == channel;
    }

    asio::awaitable<std::size_t> deliver(std::string_view channel, std::string_view payload) {
        std::size_t receivers = 0;
        // A new session may be accepted between writes; index instead of iterating.
        for (std::size_t index = 0; index < sessions_.size(); ++index) {
            const auto target = sessions_[index];
            if (!target->socket_.is_open()) {
                continue;
            }
            if (target->channels_.contains(std::string(channel))) {
                const auto frame = "*3\r\n" + redis_bulk_reply("message") + redis_bulk_reply(channel) + redis_bulk_reply(payload);
                co_await asio::async_write(target->socket_, asio::buffer(frame), asio::use_awaitable);
                ++receivers;
            }
            for (const auto& pattern : target->patterns_) {
                if (matches(pattern, channel)) {
                    const auto frame = "*4\r\n" + redis_bulk_reply("pmessage") + redis_bulk_reply(pattern) + redis_bulk_reply(channel) + redis_bulk_reply(payload);
                    co_await asio::async_write(target->socket_, asio::buffer(frame), asio::use_awaitable);
                    ++receivers;
                }
            }
        }
        co_return receivers;
    }

    asio::awaitable<void> serve(std::shared_ptr<session> current) {
        ruvia::test::redis_command_reader reader;
        try {
            for (;;) {
                const auto args = co_await reader.read(current->socket_);
                std::string reply{};
                bool close_after_reply = false;
                if (args.front() == "SELECT" || args.front() == "AUTH") {
                    reply = "+OK\r\n";
                } else if (args.front() == "PUBLISH") {
                    const auto receivers = co_await deliver(args.at(1), args.at(2));
                    reply = ":" + std::string(std::to_string(receivers)) + "\r\n";
                } else if (args.front() == "SUBSCRIBE" || args.front() == "PSUBSCRIBE") {
                    const bool pattern = args.front() == "PSUBSCRIBE";
                    for (std::size_t index = 1; index < args.size(); ++index) {
                        const auto& name = args[index];
                        // A command whose reply never comes.
                        if (name == "unanswered") {
                            continue;
                        }
                        if (name == "denied") {
                            reply += "-NOPERM no permissions to access this channel\r\n";
                            continue;
                        }
                        if (name == "malformed") {
                            reply += "*2\r\n" + redis_bulk_reply("subscribe") + redis_bulk_reply(name);
                            continue;
                        }
                        (pattern ? current->patterns_ : current->channels_).insert(name);
                        reply += push(pattern ? "psubscribe" : "subscribe", name, current->channels_.size() + current->patterns_.size());
                        if (name == "close") {
                            close_after_reply = true;
                        }
                    }
                } else if (args.front() == "UNSUBSCRIBE" || args.front() == "PUNSUBSCRIBE") {
                    const bool pattern = args.front() == "PUNSUBSCRIBE";
                    auto& names = pattern ? current->patterns_ : current->channels_;
                    const auto kind = pattern ? "punsubscribe" : "unsubscribe";
                    if (args.size() == 1 && names.empty()) {
                        reply = "*3\r\n" + redis_bulk_reply(kind) + "$-1\r\n:" + std::string(std::to_string(current->channels_.size() + current->patterns_.size())) + "\r\n";
                    } else if (args.size() == 1) {
                        while (!names.empty()) {
                            const auto name = *names.begin();
                            names.erase(names.begin());
                            reply += push(kind, name, current->channels_.size() + current->patterns_.size());
                        }
                    } else {
                        for (std::size_t index = 1; index < args.size(); ++index) {
                            names.erase(args[index]);
                            reply += push(kind, args[index], current->channels_.size() + current->patterns_.size());
                        }
                    }
                } else if (args.front() == "PING") {
                    ++pings_;
                    if (ping_ == ping_policy::ignore) {
                        continue;
                    }
                    reply = current->channels_.empty() && current->patterns_.empty() ? std::string("+PONG\r\n") : "*2\r\n" + redis_bulk_reply("pong") + redis_bulk_reply("");
                } else {
                    reply = "-ERR unknown command\r\n";
                }
                co_await asio::async_write(current->socket_, asio::buffer(reply), asio::use_awaitable);
                if ((args.front() == "UNSUBSCRIBE" || args.front() == "PUNSUBSCRIBE") &&
                    unsubscribe_read_gate_.expiry() == asio::steady_timer::time_point::max()) {
                    std::error_code gate_error;
                    co_await unsubscribe_read_gate_.async_wait(asio::redirect_error(asio::use_awaitable, gate_error));
                }
                if (close_after_reply) {
                    std::error_code ignored;
                    current->socket_.close(ignored);
                    co_return;
                }
            }
        } catch (const std::system_error&) {
            std::error_code ignored;
            current->socket_.close(ignored);
        }
    }

    const ping_policy ping_;
    std::atomic<std::size_t> pings_{0};
    asio::io_context io_;
    asio::steady_timer unsubscribe_read_gate_{io_};
    asio::ip::tcp::acceptor acceptor_;
    std::uint16_t port_;
    std::vector<std::shared_ptr<session>> sessions_{};
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::future<void> done_;
    std::thread thread_;
};

ruvia::task<void> check_events_arrive_in_wire_order(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    auto subscription = redis.subscription();

    bool rejected_early_read = false;
    try {
        (void)co_await subscription.read();
    } catch (const std::logic_error&) {
        rejected_early_read = true;
    }
    EXPECT_TRUE(rejected_early_read);

    co_await subscription.subscribe("news", std::string_view("bin\0ary", 7));
    co_await subscription.psubscribe("news*");

    auto first = co_await subscription.read();
    EXPECT_TRUE(first && first->confirmation() && !first->message());
    EXPECT_TRUE(first && first->confirmation() && first->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::subscribed);
    EXPECT_TRUE(first && first->confirmation() && first->confirmation()->name() == "news" && first->confirmation()->subscription_count() == 1);
    auto second = co_await subscription.read();
    EXPECT_TRUE(second && second->confirmation() && second->confirmation()->name() == std::string_view("bin\0ary", 7) && second->confirmation()->subscription_count() == 2);
    auto third = co_await subscription.read();
    EXPECT_TRUE(third && third->confirmation() && third->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::pattern_subscribed);
    EXPECT_TRUE(third && third->confirmation() && third->confirmation()->name() == "news*" && third->confirmation()->subscription_count() == 3);

    // The ordinary pool publishes; the dedicated connection receives both the
    // direct and the pattern delivery, in that order.
    const auto receivers = co_await redis.publish("news", std::string_view("pay\0load", 8));
    EXPECT_TRUE(receivers == 2);
    auto message = co_await subscription.read();
    EXPECT_TRUE(message && message->message() && !message->confirmation());
    EXPECT_TRUE(message && message->message() && message->message()->channel() == "news" && !message->message()->pattern());
    EXPECT_TRUE(message && message->message() && message->message()->payload() == std::string_view("pay\0load", 8));
    // The event borrows the current reply until the next read starts.
    const std::string retained(message->message()->payload());
    auto pattern_message = co_await subscription.read();
    EXPECT_TRUE(pattern_message && pattern_message->message());
    EXPECT_TRUE(pattern_message && pattern_message->message() && pattern_message->message()->pattern() == "news*" && pattern_message->message()->channel() == "news");
    EXPECT_TRUE(pattern_message && pattern_message->message() && pattern_message->message()->payload() == retained);

    auto pipeline = redis.pipeline();
    pipeline.publish("nobody", "x").publish("newsroom", "y");
    const auto counts = co_await std::move(pipeline).exec();
    EXPECT_TRUE(counts.size() == 2 && counts[0].integer() == 0 && counts[1].integer() == 1);
    auto room = co_await subscription.read();
    EXPECT_TRUE(room && room->message() && room->message()->pattern() == "news*" && room->message()->channel() == "newsroom" && room->message()->payload() == "y");

    co_await subscription.unsubscribe("news");
    auto left = co_await subscription.read();
    EXPECT_TRUE(left && left->confirmation() && left->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::unsubscribed);
    EXPECT_TRUE(left && left->confirmation() && left->confirmation()->name() == "news" && left->confirmation()->subscription_count() == 2);
    co_await subscription.punsubscribe();
    auto left_pattern = co_await subscription.read();
    EXPECT_TRUE(left_pattern && left_pattern->confirmation() && left_pattern->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::pattern_unsubscribed);
    EXPECT_TRUE(left_pattern && left_pattern->confirmation() && left_pattern->confirmation()->name() == "news*" && left_pattern->confirmation()->subscription_count() == 1);
    co_await subscription.punsubscribe();
    auto nothing_left = co_await subscription.read();
    EXPECT_TRUE(nothing_left && nothing_left->confirmation() && nothing_left->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::pattern_unsubscribed);
    EXPECT_TRUE(nothing_left && nothing_left->confirmation() && !nothing_left->confirmation()->name());
    EXPECT_TRUE(nothing_left && nothing_left->confirmation() && nothing_left->confirmation()->subscription_count() == 1);

    bool rejected_empty = false;
    try {
        (void)subscription.subscribe({});
    } catch (const std::invalid_argument&) {
        rejected_empty = true;
    }
    EXPECT_TRUE(rejected_empty);

    co_await client.shutdown();
}

ruvia::task<void> check_empty_names_keep_their_wire_identity(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    auto subscription = redis.subscription();
    co_await subscription.subscribe("");
    co_await subscription.psubscribe("");
    auto event = co_await subscription.read();
    EXPECT_TRUE(event && event->confirmation() && !event->message());
    if (event && event->confirmation()) {
        EXPECT_EQ(event->confirmation()->kind(), ruvia::redis_pubsub_confirmation_kind::subscribed);
        EXPECT_TRUE(event->confirmation()->name().has_value());
        EXPECT_TRUE(event->confirmation()->name() == "");
        EXPECT_EQ(event->confirmation()->subscription_count(), 1);
    }
    event = co_await subscription.read();
    if (event && event->confirmation()) {
        EXPECT_EQ(event->confirmation()->kind(), ruvia::redis_pubsub_confirmation_kind::pattern_subscribed);
        EXPECT_TRUE(event->confirmation()->name() == "");
        EXPECT_EQ(event->confirmation()->subscription_count(), 2);
    } else {
        EXPECT_TRUE(false);
    }
    const auto payload = std::string_view("a\0b", 3);
    EXPECT_EQ(co_await redis.publish("", payload), 2);
    for (const bool pattern : {false, true}) {
        event = co_await subscription.read();
        EXPECT_TRUE(event && event->message() && !event->confirmation());
        if (event && event->message()) {
            EXPECT_EQ(event->message()->channel(), "");
            EXPECT_EQ(event->message()->payload(), payload);
            EXPECT_EQ(event->message()->pattern().has_value(), pattern);
            if (pattern) {
                EXPECT_TRUE(event->message()->pattern() == "");
            }
        }
    }
    for (const bool pattern : {false, true}) {
        for (const bool remove_empty_name : {true, false}) {
            if (pattern) {
                if (remove_empty_name) {
                    co_await subscription.punsubscribe("");
                } else {
                    co_await subscription.punsubscribe();
                }
            } else if (remove_empty_name) {
                co_await subscription.unsubscribe("");
            } else {
                co_await subscription.unsubscribe();
            }
            event = co_await subscription.read();
            EXPECT_TRUE(event && event->confirmation());
            if (event && event->confirmation()) {
                EXPECT_EQ(event->confirmation()->kind(), pattern ? ruvia::redis_pubsub_confirmation_kind::pattern_unsubscribed : ruvia::redis_pubsub_confirmation_kind::unsubscribed);
                EXPECT_EQ(event->confirmation()->name().has_value(), remove_empty_name);
                if (remove_empty_name) {
                    EXPECT_TRUE(event->confirmation()->name() == "");
                }
                EXPECT_EQ(event->confirmation()->subscription_count(), pattern ? 0 : 1);
            }
        }
    }
    co_await client.shutdown();
}

ruvia::task<void> check_error_reply_keeps_connection(ruvia::redis_client& client) {
    co_await client.connect();
    auto redis = client.executor();
    auto subscription = redis.subscription();
    const std::string allowed_name(64 * 1024, 'a');
    const std::array<std::string_view, 2> channels{"denied", allowed_name};
    co_await subscription.subscribe(channels);
    bool denied = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        denied = error.code() == ruvia::backend_error_code::command_failed;
    }
    EXPECT_TRUE(denied);
    auto allowed = co_await subscription.read();
    EXPECT_TRUE(allowed && allowed->confirmation() && allowed->confirmation()->kind() == ruvia::redis_pubsub_confirmation_kind::subscribed && allowed->confirmation()->name() == allowed_name);
    EXPECT_TRUE(co_await redis.publish(allowed_name, "still open") == 1);
    auto message = co_await subscription.read();
    EXPECT_TRUE(message && message->message() && message->message()->payload() == "still open");
    co_await client.shutdown();
}

ruvia::task<void> check_server_close_is_an_io_error(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"close"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "close");
    bool io_error = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        io_error = error.code() == ruvia::backend_error_code::io_error;
    }
    EXPECT_TRUE(io_error);
    // Closed is terminal: the stream ends and commands report it.
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    bool closed = false;
    try {
        co_await subscription.subscribe(channels);
    } catch (const ruvia::redis_error& error) {
        closed = error.code() == ruvia::backend_error_code::closing;
    }
    EXPECT_TRUE(closed);
    co_await client.shutdown();
}

ruvia::task<void> check_malformed_push_closes(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"malformed"};
    co_await subscription.subscribe(channels);
    bool protocol_error = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        protocol_error = error.code() == ruvia::backend_error_code::protocol_error;
    }
    EXPECT_TRUE(protocol_error);
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

ruvia::task<void> check_read_timeout(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = std::chrono::milliseconds(200)}).subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    bool timed_out = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    EXPECT_TRUE(timed_out);
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

ruvia::task<void> check_expired_read_rejects_buffered_confirmation(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = std::chrono::seconds(2)}).subscription();
    // The peer writes both confirmations in one response to this command.
    co_await subscription.subscribe("first", "second");
    const auto first = co_await subscription.read();
    EXPECT_TRUE(first && first->confirmation() && first->confirmation()->name() == "first");

    bool timed_out = false;
    try {
        const auto deadline = std::chrono::steady_clock::now();
        (void)co_await subscription.read({.timeout_ = ruvia::operation_timeout(deadline)});
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    EXPECT_TRUE(timed_out);
    EXPECT_FALSE((co_await subscription.read()).has_value());
    co_await client.shutdown();
}

// A read's own operation: an already-stopped token leaves the subscription
// open, while a timeout or stop request of a waiting read closes it and fails
// that read rather than ending the stream.
ruvia::task<void> check_read_operation_options(ruvia::redis_client& client, bool cancel) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    const auto failure_of = [](ruvia::task<std::optional<ruvia::redis_pubsub_event>> read) -> ruvia::task<std::optional<std::error_code>> {
        try {
            (void)co_await std::move(read);
        } catch (const ruvia::redis_error& error) {
            co_return error.code();
        }
        co_return std::nullopt;
    };
    ruvia::stop_source stopped;
    stopped.request_stop();
    EXPECT_TRUE(co_await failure_of(subscription.read({.stop_token_ = stopped.token()})) == ruvia::backend_error_code::cancelled);
    EXPECT_THROW((void)subscription.read({.timeout_ = std::chrono::milliseconds(0)}), std::invalid_argument);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    ruvia::stop_source stop;
    ruvia::task_group stopper(client.worker());
    const auto stop_later = [&]() -> ruvia::task<void> {
        (void)co_await ruvia::sleep_for(client.worker(), std::chrono::milliseconds(30));
        stop.request_stop();
    };
    ruvia::operation_options operation{.timeout_ = std::chrono::milliseconds(30)};
    if (cancel) {
        operation = {.stop_token_ = stop.token()};
        stopper.spawn(stop_later());
    }
    const auto code = co_await failure_of(subscription.read(std::move(operation)));
    co_await stopper.join();
    EXPECT_TRUE(code == (cancel ? ruvia::backend_error_code::cancelled : ruvia::backend_error_code::timeout));
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

ruvia::task<void> check_stop_token_ends_the_stream(ruvia::redis_client& client, ruvia::stop_source& stop, std::promise<void>& confirmed_promise) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.stop_token_ = stop.token()}).subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    // The test thread requests the stop while this read is pending.
    confirmed_promise.set_value();
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    bool cancelled = false;
    try {
        co_await subscription.subscribe(channels);
    } catch (const ruvia::redis_error& error) {
        cancelled = error.code() == ruvia::backend_error_code::cancelled;
    }
    EXPECT_TRUE(cancelled);
    co_await client.shutdown();
}

ruvia::task<void> check_abort_and_concurrent_reads(ruvia::redis_client& client) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");

    bool pending_ended = false;
    bool second_rejected = false;
    ruvia::task_group scope(client.worker());
    scope.spawn([](ruvia::redis_subscription& target, bool& ended) -> ruvia::task<void> {
        ended = !(co_await target.read()).has_value();
    }(subscription, pending_ended));
    scope.spawn([](ruvia::redis_subscription& target, bool& rejected) -> ruvia::task<void> {
        try {
            (void)co_await target.read();
        } catch (const std::logic_error&) {
            rejected = true;
        }
        target.abort();
    }(subscription, second_rejected));
    co_await scope.join();
    EXPECT_TRUE(second_rejected);
    EXPECT_TRUE(pending_ended);
    co_await client.shutdown();
}

ruvia::task<void> check_client_request_stop_ends_pending_read(ruvia::redis_client& client, std::promise<void>& confirmed_promise) {
    co_await client.connect();
    auto subscription = client.executor().subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    // The test thread requests client stop while this read is pending.
    confirmed_promise.set_value();
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

constexpr auto idle_probe_interval = std::chrono::milliseconds(100);
// Bounds every probe test so a probe that never fires fails instead of hanging.
constexpr auto probe_test_timeout = std::chrono::seconds(5);

[[nodiscard]] ruvia::redis_config probed_config(const pubsub_peer& peer) {
    auto config = peer.config();
    config.subscription_ping_interval_ = idle_probe_interval;
    return config;
}

ruvia::task<void> check_silent_peer_fails_the_idle_probe(ruvia::redis_client& client, const pubsub_peer& peer) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = probe_test_timeout}).subscription();
    const std::array<std::string_view, 1> channels{"silent"};
    co_await subscription.subscribe(channels);
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "silent");
    const auto started = std::chrono::steady_clock::now();
    bool timed_out = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_TRUE(timed_out);
    // One interval before the PING and one more for its reply; the operation
    // timeout would only end the read much later.
    EXPECT_TRUE(elapsed >= 2 * idle_probe_interval);
    EXPECT_TRUE(elapsed < probe_test_timeout / 2);
    EXPECT_TRUE(peer.pings() == 1);
    // Closed is terminal.
    EXPECT_TRUE(!(co_await subscription.read()).has_value());
    co_await client.shutdown();
}

ruvia::task<void> read_late_message(ruvia::redis_subscription& subscription, std::optional<std::string>& payload) {
    auto event = co_await subscription.read();
    EXPECT_TRUE(event && event->message() && !event->confirmation());
    if (event && event->message()) {
        payload.emplace(event->message()->payload());
    }
}

ruvia::task<void> publish_after_idle_intervals(ruvia::redis_executor redis, const ruvia::worker_ref& worker) {
    (void)co_await ruvia::sleep_for(worker, 5 * idle_probe_interval);
    EXPECT_TRUE(co_await redis.publish("quiet", "late") == 1);
}

ruvia::task<void> check_answered_probes_keep_an_idle_subscription(ruvia::redis_client& client, const pubsub_peer& peer) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = probe_test_timeout}).subscription();
    co_await subscription.subscribe("quiet");
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "quiet");
    std::optional<std::string> payload;
    ruvia::task_group scope(client.worker());
    scope.spawn(read_late_message(subscription, payload));
    scope.spawn(publish_after_idle_intervals(client.executor(), client.worker()));
    co_await scope.join();
    // The read outlived several intervals and returned the message itself:
    // every PING reply was consumed internally.
    EXPECT_TRUE(payload == "late");
    EXPECT_TRUE(peer.pings() >= 2);
    co_await client.shutdown();
}

ruvia::task<void> check_unsubscribed_connection_consumes_plain_pong(ruvia::redis_client& client, const pubsub_peer& peer) {
    co_await client.connect();
    const auto read_timeout = 4 * idle_probe_interval;
    auto subscription = client.executor().with_options({.timeout_ = read_timeout}).subscription();
    co_await subscription.subscribe("quiet");
    auto confirmed = co_await subscription.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation() && confirmed->confirmation()->name() == "quiet");
    co_await subscription.unsubscribe();
    auto left = co_await subscription.read();
    EXPECT_TRUE(left && left->confirmation() && left->confirmation()->subscription_count() == 0);
    // Without subscriptions the connection is back in normal mode and the
    // peer answers +PONG; consuming it leaves only the operation timeout.
    const auto started = std::chrono::steady_clock::now();
    bool timed_out = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    EXPECT_TRUE(timed_out);
    EXPECT_TRUE(std::chrono::steady_clock::now() - started >= read_timeout);
    EXPECT_TRUE(peer.pings() >= 2);
    co_await client.shutdown();
}

ruvia::task<void> check_unanswered_command_stands_in_for_the_ping(ruvia::redis_client& client, const pubsub_peer& peer) {
    co_await client.connect();
    auto subscription = client.executor().with_options({.timeout_ = probe_test_timeout}).subscription();
    const std::array<std::string_view, 1> channels{"unanswered"};
    co_await subscription.subscribe(channels);
    const auto started = std::chrono::steady_clock::now();
    bool timed_out = false;
    try {
        (void)co_await subscription.read();
    } catch (const ruvia::redis_error& error) {
        timed_out = error.code() == ruvia::backend_error_code::timeout;
    }
    const auto elapsed = std::chrono::steady_clock::now() - started;
    EXPECT_TRUE(timed_out);
    EXPECT_TRUE(elapsed >= 2 * idle_probe_interval);
    EXPECT_TRUE(elapsed < probe_test_timeout / 2);
    // The SUBSCRIBE still owed its reply, so no PING was sent.
    EXPECT_TRUE(peer.pings() == 0);
    co_await client.shutdown();
}

ruvia::task<void> expect_subscription_confirmation(ruvia::redis_subscription& subscription, ruvia::redis_pubsub_confirmation_kind kind, std::optional<std::string_view> name, std::int64_t count) {
    const auto event = co_await subscription.read();
    const auto* confirmation = event ? event->confirmation() : nullptr;
    EXPECT_NE(confirmation, nullptr);
    if (confirmation != nullptr) {
        EXPECT_EQ(confirmation->kind(), kind);
        EXPECT_EQ(confirmation->name(), name);
        EXPECT_EQ(confirmation->subscription_count(), count);
    }
}

ruvia::task<void> expect_subscription_message(ruvia::redis_subscription& subscription, std::string_view channel, std::optional<std::string_view> pattern, std::string_view payload) {
    const auto event = co_await subscription.read();
    const auto* message = event ? event->message() : nullptr;
    EXPECT_NE(message, nullptr);
    if (message != nullptr) {
        EXPECT_EQ(message->channel(), channel);
        EXPECT_EQ(message->pattern(), pattern);
        EXPECT_EQ(message->payload(), payload);
    }
}

TEST(Ruvia, redis_subscription_read_requires_a_completed_subscribe_write) {
    using namespace std::chrono_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    for (const bool pattern : {false, true}) {
        SCOPED_TRACE(pattern ? "pattern" : "channel");
        pubsub_peer peer;
        peer.hold_reads_after_unsubscribe();
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto worker = ruvia::event_loop_attachment(io);
        auto config = peer.config();
        config.command_timeout_ = 5s;
        ruvia::redis_client client(worker.loop(), config);
        ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
            auto subscription = connected.executor().with_options({.timeout_ = 5s}).subscription();
            if (pattern) {
                co_await subscription.punsubscribe();
            } else {
                co_await subscription.unsubscribe();
            }

            // A stopped token bounds erroneous reads without consuming a
            // pending confirmation. Read eligibility precedes cancellation.
            ruvia::stop_source stopped;
            stopped.request_stop();
            const auto expect_early_read_rejected = [&]() -> ruvia::task<void> {
                try {
                    (void)co_await subscription.read({.stop_token_ = stopped.token()});
                    ADD_FAILURE() << "read was allowed before the initial subscribe write completed";
                } catch (const std::logic_error&) {
                } catch (const ruvia::redis_error& error) {
                    ADD_FAILURE() << "expected an early-read logic error, got " << error.what();
                }
            };
            co_await expect_early_read_rejected();

            // The peer isn't reading the socket yet. Saturate the send buffer
            // so the write is suspended when spawn() returns on this worker.
            const std::string name(8 * 1024 * 1024, 'x');
            bool written = false;
            ruvia::task_group writer(connected.worker());
            writer.spawn([](ruvia::task<void> write, bool& finished) -> ruvia::task<void> {
                co_await std::move(write);
                finished = true;
            }(pattern ? subscription.psubscribe(name) : subscription.subscribe(name), written));
            EXPECT_FALSE(written);
            co_await expect_early_read_rejected();
            peer.release_reads_after_unsubscribe();
            co_await writer.join();

            co_await expect_subscription_confirmation(subscription, pattern ? pattern_unsubscribed : unsubscribed, std::nullopt, 0);
            co_await expect_subscription_confirmation(subscription, pattern ? pattern_subscribed : subscribed, name, 1);
        });
    }
}

TEST(Ruvia, redis_subscription_delivers_confirmations_and_messages_in_wire_order) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_events_arrive_in_wire_order(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_error_reply_leaves_the_connection_open) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_error_reply_keeps_connection(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_reports_server_close_and_stays_closed) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_server_close_is_an_io_error(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_closes_on_a_malformed_push) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_malformed_push_closes(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_read_honors_the_operation_timeout) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_read_timeout(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_expired_read_rejects_a_buffered_confirmation) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_expired_read_rejects_buffered_confirmation(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_read_takes_its_own_operation_options) {
    for (const bool cancel : {false, true}) {
        SCOPED_TRACE(cancel ? "cancelled" : "timed out");
        pubsub_peer peer;
        ruvia::worker_pool pool({.loop_count_ = 1});
        ruvia::redis_client client(pool.loop(0), peer.config());
        pool.start();
        pool.loop(0).submit(check_read_operation_options(client, cancel)).take_value().take_value();
        pool.request_stop();
        pool.join();
    }
}

TEST(Ruvia, redis_subscription_stop_token_ends_the_stream) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    ruvia::stop_source stop;
    pool.start();
    std::promise<void> confirmed;
    auto operation = pool.loop(0).submit(check_stop_token_ends_the_stream(client, stop, confirmed)).take_value();
    confirmed.get_future().get();
    stop.request_stop();
    std::move(operation).take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_abort_ends_a_pending_read_and_rejects_a_second) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_abort_and_concurrent_reads(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_client_request_stop_ends_a_pending_read) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    std::promise<void> confirmed;
    auto operation = pool.loop(0).submit(check_client_request_stop_ends_pending_read(client, confirmed)).take_value();
    confirmed.get_future().get();
    client.request_stop();
    std::move(operation).take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_distinguishes_empty_channel_empty_pattern_and_nil) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), peer.config());
    pool.start();
    pool.loop(0).submit(check_empty_names_keep_their_wire_identity(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_typed_events_against_live_redis) {
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    using enum ruvia::redis_pubsub_confirmation_kind;
    redis_client_test::with_live_redis_commands([](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto redis = client.executor().with_options({.timeout_ = 2s});
        auto subscription = redis.subscription();
        // The shared suffix keeps both patterns from matching other processes' channels.
        const auto channel = ruvia::test::isolated_name("ruvia:pubsub:news:\0direct"sv);
        const auto news = ruvia::test::isolated_name("ruvia:pubsub:news:*"sv);
        const auto notes = ruvia::test::isolated_name("ruvia:pubsub:[mn]otes:?"sv);
        const auto notes_channel = ruvia::test::isolated_name("ruvia:pubsub:notes:a"sv);
        constexpr auto binary = "pay\0load\r\n\xff"sv;

        co_await subscription.subscribe(channel, channel, "");
        co_await subscription.psubscribe(news, notes);
        co_await expect_subscription_confirmation(subscription, subscribed, channel, 1);
        co_await expect_subscription_confirmation(subscription, subscribed, channel, 1);
        co_await expect_subscription_confirmation(subscription, subscribed, ""sv, 2);
        co_await expect_subscription_confirmation(subscription, pattern_subscribed, news, 3);
        co_await expect_subscription_confirmation(subscription, pattern_subscribed, notes, 4);

        EXPECT_EQ(co_await redis.publish(channel, binary), 2);
        co_await expect_subscription_message(subscription, channel, std::nullopt, binary);
        co_await expect_subscription_message(subscription, channel, news, binary);
        EXPECT_EQ(co_await redis.publish("", ""), 1);
        co_await expect_subscription_message(subscription, "", std::nullopt, "");

        co_await subscription.unsubscribe(channel, "");
        co_await expect_subscription_confirmation(subscription, unsubscribed, channel, 3);
        co_await expect_subscription_confirmation(subscription, unsubscribed, ""sv, 2);
        co_await subscription.unsubscribe();
        co_await expect_subscription_confirmation(subscription, unsubscribed, std::nullopt, 2);
        EXPECT_EQ(co_await redis.publish(channel, binary), 1);
        co_await expect_subscription_message(subscription, channel, news, binary);

        co_await subscription.punsubscribe(news);
        co_await expect_subscription_confirmation(subscription, pattern_unsubscribed, news, 1);
        EXPECT_EQ(co_await redis.publish(channel, binary), 0);
        EXPECT_EQ(co_await redis.publish(notes_channel, binary), 1);
        co_await expect_subscription_message(subscription, notes_channel, notes, binary);
        co_await subscription.punsubscribe();
        co_await expect_subscription_confirmation(subscription, pattern_unsubscribed, notes, 0);
        co_await subscription.punsubscribe();
        co_await expect_subscription_confirmation(subscription, pattern_unsubscribed, std::nullopt, 0);

        co_await subscription.subscribe(channel);
        co_await expect_subscription_confirmation(subscription, subscribed, channel, 1);
        EXPECT_EQ(co_await redis.publish(channel, binary), 1);
        co_await expect_subscription_message(subscription, channel, std::nullopt, binary);
    });
}

TEST(Ruvia, redis_subscription_cancellation_and_reuse_against_live_redis) {
    using namespace std::chrono_literals;
    using namespace std::string_view_literals;
    redis_client_test::with_live_redis_commands([](ruvia::redis_client& client) -> ruvia::task<void> {
        const auto redis = client.executor().with_options({.timeout_ = 2s});
        auto subscription = redis.subscription();
        const auto channel = ruvia::test::isolated_name("ruvia:pubsub:cancellation"sv);
        co_await subscription.subscribe(channel);
        const auto expect_cancelled_read = [&](ruvia::stop_token token) -> ruvia::task<void> {
            std::optional<std::error_code> code;
            try {
                (void)co_await subscription.read({.stop_token_ = std::move(token)});
            } catch (const ruvia::redis_error& error) {
                code = error.code();
            }
            EXPECT_EQ(code, ruvia::backend_error_code::cancelled);
        };

        ruvia::stop_source already_stopped;
        already_stopped.request_stop();
        co_await expect_cancelled_read(already_stopped.token());
        co_await expect_subscription_confirmation(subscription, ruvia::redis_pubsub_confirmation_kind::subscribed, channel, 1);

        ruvia::stop_source in_flight;
        ruvia::task_group waiting(client.worker());
        waiting.spawn(expect_cancelled_read(in_flight.token()));
        in_flight.request_stop();
        co_await waiting.join();
        EXPECT_FALSE((co_await subscription.read()).has_value());

        // Redis may observe the closed socket after the publisher's next command.
        const auto deadline = std::chrono::steady_clock::now() + 1s;
        auto receivers = co_await redis.publish(channel, "retired");
        while (receivers != 0 && std::chrono::steady_clock::now() < deadline) {
            (void)co_await ruvia::sleep_for(client.worker(), 5ms);
            receivers = co_await redis.publish(channel, "retired");
        }
        EXPECT_EQ(receivers, 0);

        auto replacement = redis.subscription();
        co_await replacement.subscribe(channel);
        co_await expect_subscription_confirmation(replacement, ruvia::redis_pubsub_confirmation_kind::subscribed, channel, 1);
        EXPECT_EQ(co_await redis.publish(channel, "fresh"), 1);
        co_await expect_subscription_message(replacement, channel, std::nullopt, "fresh");
    });
}

TEST(Ruvia, redis_subscription_idle_probe_fails_a_silent_peer) {
    pubsub_peer peer(ping_policy::ignore);
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_silent_peer_fails_the_idle_probe(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_answered_probes_keep_an_idle_subscription) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_answered_probes_keep_an_idle_subscription(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_idle_probe_accepts_the_unsubscribed_pong) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_unsubscribed_connection_consumes_plain_pong(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

TEST(Ruvia, redis_subscription_idle_probe_relies_on_an_unanswered_command) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    ruvia::redis_client client(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_unanswered_command_stands_in_for_the_ping(client, peer)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

ruvia::task<void> check_subscription_retained_past_shutdown(std::optional<ruvia::redis_client>& client) {
    co_await client->connect();
    auto retained = client->executor().subscription();
    co_await retained.subscribe("events");
    const auto confirmed = co_await retained.read();
    EXPECT_TRUE(confirmed && confirmed->confirmation());
    co_await client->shutdown();
    client.reset();
    retained.abort();
    bool read_rejected = false;
    try {
        (void)co_await retained.read();
    } catch (const std::logic_error&) {
        read_rejected = true;
    }
    bool subscribe_rejected = false;
    try {
        (void)retained.subscribe("other");
    } catch (const std::logic_error&) {
        subscribe_rejected = true;
    }
    EXPECT_TRUE(read_rejected);
    EXPECT_TRUE(subscribe_rejected);
}

TEST(Ruvia, redis_subscription_retained_past_client_shutdown_expires_cleanly) {
    pubsub_peer peer;
    ruvia::worker_pool pool({.loop_count_ = 1});
    std::optional<ruvia::redis_client> client;
    client.emplace(pool.loop(0), probed_config(peer));
    pool.start();
    pool.loop(0).submit(check_subscription_retained_past_shutdown(client)).take_value().take_value();
    pool.request_stop();
    pool.join();
}

}  // namespace redis_subscription_tests

TEST(Ruvia, redis_subscription_escaped_cold_task_and_moved_from_script_contracts) {
    using namespace std::chrono_literals;

    ruvia::redis_script script("return ARGV[1]");
    EXPECT_FALSE(script.empty());
    EXPECT_TRUE(static_cast<bool>(script));
    EXPECT_EQ(script.body(), "return ARGV[1]");
    EXPECT_EQ(script.sha1().size(), std::size_t{40});

    const ruvia::redis_script moved_target(std::move(script));
    EXPECT_FALSE(moved_target.empty());
    EXPECT_TRUE(script.empty());
    EXPECT_FALSE(static_cast<bool>(script));
    EXPECT_THROW((void)script.body(), std::logic_error);
    EXPECT_THROW((void)script.sha1(), std::logic_error);

    decltype(auto) io = ruvia::test::new_test_io_context();
    auto worker = ruvia::event_loop_attachment(io);
    redis_client_test::scripted_redis_peer peer({"+PONG\r\n"});
    ruvia::redis_client client(worker.loop(), ruvia::test::redis_peer_config(peer.port()));

    ruvia::test::drive_backend_client(worker, client, [&](ruvia::redis_client& connected) -> ruvia::task<void> {
        const auto redis = connected.executor().with_options({.timeout_ = 5s});
        EXPECT_THROW((void)redis.eval_script(script), std::logic_error);

        std::optional<ruvia::task<void>> escaped_subscribe;
        std::optional<ruvia::task<std::optional<ruvia::redis_pubsub_event>>> escaped_read;
        {
            auto sub = redis.subscription();
            escaped_subscribe.emplace(sub.subscribe("events"));
            escaped_read.emplace(sub.read());
        }
        // Destroying redis_subscription closes its own capability_scope; awaiting escaped cold tasks
        // throws std::logic_error without touching freed subscription state, while parent redis stays healthy.
        EXPECT_THROW((void)co_await std::move(*escaped_subscribe), std::logic_error);
        EXPECT_THROW((void)co_await std::move(*escaped_read), std::logic_error);
        co_await redis.ping();
    });
    peer.join();
}
