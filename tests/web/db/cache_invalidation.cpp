#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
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

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/error.hpp>
#include <asio/executor_work_guard.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/post.hpp>
#include <asio/read.hpp>
#include <asio/read_until.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>
#include <gtest/gtest.h>

#include "db_test_harness.h"
#include "ruvia/binary_text_encoding.h"
#include "ruvia/context.h"
#include "ruvia/crypto.h"
#include "ruvia/db_executor.h"
#ifdef RUVIA_ENABLE_POSTGRESQL
#include "ruvia/db_pg_query.h"
#endif
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_repository.h"
#include "ruvia/move_only_function.h"
#include "ruvia/worker_pool.h"
#ifdef RUVIA_ENABLE_REDIS
#include "ruvia/redis_executor.h"
#endif
#include "ruvia/router.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/test_app.h"
#include "worker_task_fixture.h"
#if defined(RUVIA_ENABLE_MARIADB) && defined(RUVIA_ENABLE_REDIS)
#include "http_server_fixture.h"
#include "ruvia/app.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/failure_report.h"
#include "ruvia/worker_timer.h"
#endif

// Removing a query-result cache id must drop every result a repository builder
// cached under that id, so the next get_first/get_exists/get_count reads the
// database again.

namespace query_cache_test {

RUVIA_DB_ENTITY(record, "records", ruvia::db_column<"v", std::string>);

constexpr std::string_view cache_id = "item";
constexpr std::chrono::milliseconds cache_lifetime = std::chrono::minutes(1);

#ifdef RUVIA_ENABLE_REDIS
// A RESP2 key-value store answering GET, SET, DEL and SCAN on every accepted
// connection. Without credentials or a database index the client sends no
// handshake. All connections run on one thread, so the map needs no lock.
class redis_store_peer final {
public:
    explicit redis_store_peer(std::optional<std::string> script_reply = std::nullopt) :
        acceptor_(io_, {asio::ip::address_v4::loopback(), 0}),
        work_(asio::make_work_guard(io_)),
        script_reply_(std::move(script_reply)),
        thread_([this] {
            io_.run();
        }) {
        asio::co_spawn(io_, accept_connections(), [this](std::exception_ptr failure) {
            record_failure(failure);
        });
    }

    redis_store_peer(const redis_store_peer&) = delete;
    redis_store_peer& operator=(const redis_store_peer&) = delete;

    ~redis_store_peer() {
        asio::post(io_, [this] {
            closing_ = true;
            std::error_code ignored;
            acceptor_.close(ignored);
            for (const auto& socket : sockets_) {
                socket->close(ignored);
            }
            work_.reset();
        });
        thread_.join();
    }

    [[nodiscard]] std::uint16_t port() const {
        return acceptor_.local_endpoint().port();
    }

    // Every later GET answers `value`, whatever the key, until the peer ends.
    void poison_reads(std::string_view value) {
        std::promise<void> poisoned;
        auto result = poisoned.get_future();
        asio::post(io_, [this, &poisoned, value = std::string(value)]() mutable {
            poison_ = std::move(value);
            poisoned.set_value();
        });
        result.get();
    }

    void stall_next_read(ruvia::move_only_function<void()> on_read) {
        std::promise<void> configured;
        auto ready = configured.get_future();
        asio::post(io_, [this, &configured, on_read = std::move(on_read)]() mutable {
            on_read_ = std::move(on_read);
            configured.set_value();
        });
        ready.get();
    }

    // Advance the store's clock without making the test sleep.
    void advance_time(std::chrono::milliseconds elapsed) {
        std::promise<void> advanced;
        auto result = advanced.get_future();
        asio::post(io_, [this, &advanced, elapsed] {
            now_ += elapsed;
            std::erase_if(store_, [this](const auto& item) {
                return item.second.expires_ && *item.second.expires_ <= now_;
            });
            advanced.set_value();
        });
        result.get();
    }

    // Rethrows the first connection failure instead of reporting a count.
    [[nodiscard]] std::size_t key_count() {
        std::promise<std::size_t> counted;
        auto result = counted.get_future();
        asio::post(io_, [this, &counted] {
            if (failure_) {
                counted.set_exception(failure_);
            } else {
                counted.set_value(store_.size());
            }
        });
        return result.get();
    }

private:
    using socket_type = asio::ip::tcp::socket;

    void record_failure(std::exception_ptr failure) noexcept {
        if (failure && !failure_) {
            failure_ = failure;
        }
    }

    [[nodiscard]] bool closed(const std::error_code& error) const noexcept {
        return error == asio::error::eof || error == asio::error::connection_reset || error == asio::error::connection_aborted || (closing_ && (error == asio::error::operation_aborted || error == asio::error::bad_descriptor));
    }

    asio::awaitable<void> accept_connections() {
        try {
            for (;;) {
                auto socket = std::make_shared<socket_type>(io_);
                co_await acceptor_.async_accept(*socket, asio::use_awaitable);
                sockets_.push_back(socket);
                asio::co_spawn(io_, serve(socket), [this](std::exception_ptr failure) {
                    record_failure(failure);
                });
            }
        } catch (const std::system_error& error) {
            if (!closed(error.code())) {
                throw;
            }
        }
    }

    static asio::awaitable<std::string> read_line(socket_type& socket, std::string& buffer) {
        const auto size = co_await asio::async_read_until(socket, asio::dynamic_buffer(buffer), "\r\n", asio::use_awaitable);
        std::string line(std::string_view(buffer).substr(0, size - 2));
        buffer.erase(0, size);
        co_return line;
    }

    static asio::awaitable<std::vector<std::string>> read_command(socket_type& socket, std::string& buffer) {
        const auto header = co_await read_line(socket, buffer);
        if (header.size() < 2 || header.front() != '*') {
            throw std::runtime_error("invalid RESP command array");
        }
        const auto count = std::stoull(std::string(std::string_view(header).substr(1)));
        std::vector<std::string> arguments{};
        arguments.reserve(count);
        for (std::size_t index = 0; index != count; ++index) {
            const auto length_line = co_await read_line(socket, buffer);
            if (length_line.size() < 2 || length_line.front() != '$') {
                throw std::runtime_error("invalid RESP bulk string");
            }
            const auto length = static_cast<std::size_t>(std::stoull(std::string(std::string_view(length_line).substr(1))));
            if (buffer.size() < length + 2) {
                co_await asio::async_read(socket, asio::dynamic_buffer(buffer), asio::transfer_exactly(length + 2 - buffer.size()), asio::use_awaitable);
            }
            if (buffer.compare(length, 2, "\r\n") != 0) {
                throw std::runtime_error("invalid RESP bulk ending");
            }
            arguments.emplace_back(std::string_view(buffer).substr(0, length));
            buffer.erase(0, length + 2);
        }
        co_return arguments;
    }

    // The patterns used here end in a wildcard and can include '?' or escapes.
    [[nodiscard]] static bool scan_matches(std::string_view key, std::string_view pattern) {
        while (!pattern.empty()) {
            auto ch = pattern.front();
            pattern.remove_prefix(1);
            if (ch == '*' && pattern.empty()) {
                return true;
            }
            if (key.empty()) {
                return false;
            }
            const bool wildcard = ch == '?';
            if (ch == '\\' && !pattern.empty()) {
                ch = pattern.front();
                pattern.remove_prefix(1);
            }
            if (!wildcard && ch != key.front()) {
                return false;
            }
            key.remove_prefix(1);
        }
        return key.empty();
    }

    struct entry final {
        std::string value_;
        std::optional<std::chrono::milliseconds> expires_;
    };

    [[nodiscard]] std::string execute(std::vector<std::string>& arguments) {
        if (arguments.empty()) {
            return std::string("-ERR empty command\r\n");
        }
        auto& name = arguments.front();
        std::ranges::transform(name, name.begin(), [](unsigned char value) {
            return static_cast<char>(std::toupper(value));
        });
        if (name == "GET" && arguments.size() == 2) {
            if (poison_) {
                return "$" + std::string(std::to_string(poison_->size())) + "\r\n" + *poison_ + "\r\n";
            }
            const auto found = store_.find(arguments[1]);
            if (found == store_.end()) {
                return std::string("$-1\r\n");
            }
            const auto& value = found->second.value_;
            return "$" + std::string(std::to_string(value.size())) + std::string("\r\n") + value + "\r\n";
        }
        if (name == "SET" && (arguments.size() == 3 || (arguments.size() == 5 && arguments[3] == "PX"))) {
            std::optional<std::chrono::milliseconds> expires;
            if (arguments.size() == 5) {
                const auto ttl = std::chrono::milliseconds(std::stoll(arguments[4]));
                if (ttl <= std::chrono::milliseconds::zero()) {
                    return std::string("-ERR invalid expire time\r\n");
                }
                expires = now_ + ttl;
            }
            store_.insert_or_assign(std::move(arguments[1]), entry{std::move(arguments[2]), expires});
            return std::string("+OK\r\n");
        }
        if (name == "DEL" && arguments.size() >= 2) {
            std::size_t removed = 0;
            for (std::size_t index = 1; index != arguments.size(); ++index) {
                removed += store_.erase(arguments[index]);
            }
            return ":" + std::string(std::to_string(removed)) + "\r\n";
        }
        if (name == "SCAN" && arguments.size() == 6 && arguments[1] == "0" && arguments[2] == "MATCH" && arguments[3].ends_with('*') && arguments[4] == "COUNT") {
            const std::string_view pattern = arguments[3];
            std::string values{};
            std::size_t count = 0;
            for (const auto& [key, value] : store_) {
                (void)value;
                if (scan_matches(key, pattern)) {
                    values.append("$").append(std::string(std::to_string(key.size()))).append("\r\n").append(key).append("\r\n");
                    ++count;
                }
            }
            return "*2\r\n$1\r\n0\r\n*" + std::string(std::to_string(count)) + std::string("\r\n") + values;
        }
        if (name == "MGET" && arguments.size() >= 2) {
            std::string reply = "*" + std::string(std::to_string(arguments.size() - 1)) + "\r\n";
            for (std::size_t index = 1; index < arguments.size(); ++index) {
                const auto found = store_.find(arguments[index]);
                if (found == store_.end()) {
                    reply.append("$-1\r\n");
                } else {
                    const auto& value = found->second.value_;
                    reply.append("$").append(std::string(std::to_string(value.size()))).append("\r\n").append(value).append("\r\n");
                }
            }
            return reply;
        }
        if (name == "EVALSHA" && arguments.size() >= 3) {
            return std::string("-NOSCRIPT No matching script. Please use EVAL.\r\n");
        }
        if (name == "EVAL" && arguments.size() >= 3) {
            if (script_reply_) {
                return *script_reply_;
            }
            const auto& script = arguments[1];
            const auto key_count = static_cast<std::size_t>(std::stoull(arguments[2]));
            if (3 + key_count > arguments.size()) {
                return std::string("-ERR wrong number of arguments for 'eval' command\r\n");
            }
            const auto args_offset = 3 + key_count;
            if (script.find("INCR") != std::string::npos) {
                for (std::size_t index = 0; index < key_count; ++index) {
                    const auto& key = arguments[3 + index];
                    std::uint64_t current = 0;
                    if (const auto found = store_.find(key); found != store_.end()) {
                        current = std::stoull(found->second.value_);
                    }
                    store_.insert_or_assign(key, entry{std::to_string(current + 1), std::nullopt});
                }
                return ":" + std::string(std::to_string(key_count)) + "\r\n";
            }
            if (script.find("SET") != std::string::npos && key_count >= 1 && arguments.size() == args_offset + 2 + (key_count - 1)) {
                for (std::size_t index = 1; index < key_count; ++index) {
                    const auto& gen_key = arguments[3 + index];
                    const auto found = store_.find(gen_key);
                    const std::string_view current = found == store_.end() ? std::string_view("0") : std::string_view(found->second.value_);
                    if (current != arguments[args_offset + 1 + index]) {
                        return std::string(":0\r\n");
                    }
                }
                const auto ttl = std::chrono::milliseconds(std::stoll(arguments[args_offset + 1]));
                if (ttl <= std::chrono::milliseconds::zero()) {
                    return std::string("-ERR invalid expire time\r\n");
                }
                store_.insert_or_assign(std::move(arguments[3]), entry{std::move(arguments[args_offset]), now_ + ttl});
                return std::string(":1\r\n");
            }
            return std::string("-ERR unsupported EVAL script\r\n");
        }
        return std::string("-ERR unsupported command\r\n");
    }

    asio::awaitable<void> serve(std::shared_ptr<socket_type> socket) {
        std::string buffer{};
        try {
            for (;;) {
                auto arguments = co_await read_command(*socket, buffer);
                if (!arguments.empty() && arguments.front() == "GET" && on_read_) {
                    auto on_read = std::exchange(on_read_, {});
                    on_read();
                    continue;
                }
                const auto reply = execute(arguments);
                co_await asio::async_write(*socket, asio::buffer(reply), asio::use_awaitable);
            }
        } catch (const std::system_error& error) {
            if (!closed(error.code())) {
                throw;
            }
        }
    }

    asio::io_context io_;
    asio::ip::tcp::acceptor acceptor_;
    asio::executor_work_guard<asio::io_context::executor_type> work_;
    std::vector<std::shared_ptr<socket_type>> sockets_{};
    std::map<std::string, entry, std::less<>> store_{};
    std::chrono::milliseconds now_{};
    std::optional<std::string> poison_;
    std::optional<std::string> script_reply_;
    ruvia::move_only_function<void()> on_read_;
    std::exception_ptr failure_;
    bool closing_{false};
    std::thread thread_;
};
#endif  // RUVIA_ENABLE_REDIS

// Every read names the same cache id; each result shape stores its own entry.
ruvia::task<std::string> read_one(const ruvia::db_executor& executor) {
    const auto row = co_await executor.repository<record>().query_builder().cache({.id_ = cache_id, .duration_ = cache_lifetime}).get_first();
    co_return row ? std::string(std::string_view(row->get<"v">())) : std::string("missing");
}

ruvia::task<bool> read_exists(const ruvia::db_executor& executor) {
    return executor.repository<record>().query_builder().cache({.id_ = cache_id, .duration_ = cache_lifetime}).get_exists();
}

ruvia::task<std::uint64_t> read_count(const ruvia::db_executor& executor) {
    return executor.repository<record>().query_builder().cache({.id_ = cache_id, .duration_ = cache_lifetime}).get_count();
}

ruvia::task<std::vector<std::string>> read_many(const ruvia::db_executor& executor, std::string_view id = cache_id) {
    const auto rows = co_await executor.repository<record>().query_builder().cache({.id_ = id, .duration_ = cache_lifetime}).get_many();
    std::vector<std::string> values{};
    for (std::size_t index = 0; index < rows.size(); ++index) {
        values.emplace_back(std::string_view(rows[index].get<"v">()));
    }
    co_return values;
}

ruvia::task<std::string> read_sql_cached(const ruvia::db_executor& executor, std::string_view parameter) {
    auto query = executor.repository<record>().query_builder();
    query.where(record::column<"v">() == parameter).cache({.duration_ = cache_lifetime});
    const auto row = co_await query.get_first();
    co_return row ? std::string(std::string_view(row->get<"v">())) : std::string("missing");
}

// What one concurrent cached read observed. Failures are recorded rather than
// thrown so every reader in a scope finishes on its own.
struct read_outcome final {
    std::string value_{};
    std::optional<std::error_code> error_;
    bool done_{false};
};

ruvia::task<void> read_sql_into(ruvia::db_executor executor, std::string_view parameter, read_outcome& outcome) {
    try {
        outcome.value_ = co_await read_sql_cached(executor, parameter);
    } catch (const ruvia::db_error& error) {
        outcome.error_ = error.code();
    }
    outcome.done_ = true;
}

ruvia::task<void> read_many_into(ruvia::db_executor executor, read_outcome& outcome) {
    try {
        const auto values = co_await read_many(executor);
        outcome.value_ = values.empty() ? std::string("missing") : values.front();
    } catch (const ruvia::db_error& error) {
        outcome.error_ = error.code();
    }
    outcome.done_ = true;
}

// Waits on the worker, a millisecond at a time, until `ready` holds.
template <typename predicate_type>
ruvia::task<void> wait_until(const ruvia::worker_ref& worker, predicate_type ready) {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        if (std::chrono::steady_clock::now() > give_up) {
            throw std::runtime_error("query cache test condition was not reached");
        }
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1));
    }
}

#if defined(RUVIA_ENABLE_POSTGRESQL) && defined(RUVIA_ENABLE_REDIS)
// Runs `scenario` with a connected Redis client and a database client that
// caches through it, on one event loop; both shut down before a failure is
// reported.
template <typename scenario_type>
void run_with_query_cache(redis_store_peer& redis_peer, const ruvia::db_config& database_config, scenario_type& scenario, std::optional<ruvia::positive_size> max_reply_bytes = ruvia::redis_config{}.max_reply_bytes_) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    redis_config.max_reply_bytes_ = max_reply_bytes;
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            auto store = redis.executor();
            ruvia::db_client database(attachment.loop(), database_config, store, ruvia::db_cache_config{});
            try {
                co_await database.connect();
                co_await scenario(database, store);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await database.shutdown();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        co_await redis.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    try {
        ruvia::test::drive_backend_task(attachment, exercise());
    } catch (...) {
        ruvia::test::retire_backend_attachment(attachment);
        throw;
    }
    ruvia::test::retire_backend_attachment(attachment);
}

TEST(Ruvia, db_query_result_cache_remove_invalidates_repository_result_shapes) {
    redis_store_peer redis_peer;
    // The database answers the statements the cache lets through, in order. A
    // read served from the cache consumes no reply, so a stale entry shows up
    // as the previous value and an unexpected database read as the next one.
    ruvia::test::backend_startup_peer database_peer(ruvia::test::backend_startup_peer::protocol::postgresql, false, ruvia::test::backend_startup_peer::after_startup::idle,
        std::vector<ruvia::test::backend_startup_peer::postgres_reply>({
            {.rows_ = std::vector<std::string>({std::string("one"), std::string("two"), std::string("three")})},
            {.rows_ = std::vector<std::string>({std::string("alpha")})},
            {.column_ = std::string("exists"), .rows_ = std::vector<std::string>({std::string("t")})},
            {.column_ = std::string("count"), .rows_ = std::vector<std::string>({std::string("3")})},
            {.rows_ = std::vector<std::string>({std::string("gamma")})},
            {.rows_ = std::vector<std::string>({std::string("beta")})},
            {.column_ = std::string("exists"), .rows_ = std::vector<std::string>({std::string("f")})},
            {.column_ = std::string("count"), .rows_ = std::vector<std::string>({std::string("5")})},
            {.rows_ = std::vector<std::string>({std::string("delta")})},
            {.rows_ = {"sql-entry"}},
            {.rows_ = std::vector<std::string>({std::string("epsilon")})},
        }));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            auto store = redis.executor();
            ruvia::db_client database(attachment.loop(), database_peer.config(), store, ruvia::db_cache_config{});
            try {
                co_await database.connect();
                const auto executor = database.executor();
                // First reads come from the database and fill the cache.
                const std::vector<std::string> many({std::string("one"), std::string("two"), std::string("three")});
                EXPECT_TRUE(co_await read_many(executor) == many);
                EXPECT_EQ(co_await read_one(executor), std::string("alpha"));
                EXPECT_TRUE(co_await read_exists(executor));
                EXPECT_EQ(co_await read_count(executor), std::uint64_t{3});
                EXPECT_TRUE(redis_peer.key_count() != 0);
                // Repeated reads are served from the cache; every decoded row
                // resolves its column through the result's shared names.
                EXPECT_TRUE(co_await read_many(executor) == many);
                EXPECT_EQ(co_await read_one(executor), std::string("alpha"));
                EXPECT_TRUE(co_await read_exists(executor));
                EXPECT_EQ(co_await read_count(executor), std::uint64_t{3});
                auto raw_query = executor.repository<record>().query_builder();
                raw_query.cache({.id_ = cache_id, .duration_ = cache_lifetime});
                auto cached_rows = co_await raw_query.get_raw_many();
                auto moved_rows = std::move(cached_rows);
                // Subsequent Redis reads must not invalidate an earlier result.
                EXPECT_TRUE(co_await read_many(executor) == many);
                EXPECT_EQ(moved_rows.size(), many.size());
                for (std::size_t index = 0; index < many.size(); ++index) {
                    EXPECT_TRUE(moved_rows[index].at("v").as<std::string_view>().value() == many[index]);
                }
                // A user id that spells another id plus a shape name is its own
                // entry: it reads the database instead of the "one" result.
                constexpr std::string_view suffixed_id = "item-one";
                const std::vector<std::string> gamma({std::string("gamma")});
                EXPECT_TRUE(co_await read_many(executor, suffixed_id) == gamma);
                // Removing the caller's id advances its permanent monotonic ID
                // generation counter, drops every result shape cached under it,
                // and leaves the independent id's entry alone.
                co_await executor.query_result_cache().remove(cache_id);
                EXPECT_EQ(redis_peer.key_count(), std::size_t{2});
                EXPECT_EQ(co_await read_one(executor), std::string("beta"));
                EXPECT_TRUE(!(co_await read_exists(executor)));
                EXPECT_EQ(co_await read_count(executor), std::uint64_t{5});
                EXPECT_TRUE(co_await read_many(executor, suffixed_id) == gamma);
                // A multi-id removal drops every shape for each id while keeping
                // both monotonic per-id generation fences.
                co_await executor.query_result_cache().remove(cache_id, suffixed_id);
                EXPECT_EQ(redis_peer.key_count(), std::size_t{2});
                EXPECT_TRUE(co_await read_many(executor, suffixed_id) == std::vector<std::string>({std::string("delta")}));
                EXPECT_EQ(co_await read_sql_cached(executor, "sql-key"), "sql-entry");
                // Clear uses the same cached namespace prefix without touching
                // an unrelated Redis key or deleting generation fences.
                (void)co_await store.set("outside-cache", "keep");
                co_await executor.query_result_cache().clear();
                // The unrelated key, global generation, and two per-id generation fences remain.
                EXPECT_EQ(redis_peer.key_count(), std::size_t{4});
                const auto outside = co_await store.get("outside-cache");
                EXPECT_TRUE(outside.has_value() && *outside == "keep");
                EXPECT_TRUE(co_await read_many(executor, suffixed_id) == std::vector<std::string>({std::string("epsilon")}));
            } catch (...) {
                failure = std::current_exception();
            }
            co_await database.shutdown();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        co_await redis.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    try {
        ruvia::test::drive_backend_task(attachment, exercise());
    } catch (...) {
        ruvia::test::retire_backend_attachment(attachment);
        throw;
    }
    ruvia::test::retire_backend_attachment(attachment);
}

TEST(Ruvia, db_query_result_cache_distinguishes_sql_parameter_values) {
    redis_store_peer redis_peer;
    ruvia::test::backend_startup_peer database_peer(ruvia::test::backend_startup_peer::protocol::postgresql, false, ruvia::test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("first")})}, {.rows_ = std::vector<std::string>({std::string("second")})}}));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            ruvia::db_client database(attachment.loop(), database_peer.config(), redis.executor(), ruvia::db_cache_config{});
            try {
                co_await database.connect();
                const auto executor = database.executor();
                const std::string large_parameter(8192, 'x');
                std::string different_parameter(large_parameter);
                different_parameter.back() = 'y';
                EXPECT_EQ(co_await read_sql_cached(executor, large_parameter), std::string("first"));
                EXPECT_EQ(co_await read_sql_cached(executor, large_parameter), std::string("first"));
                EXPECT_EQ(co_await read_sql_cached(executor, different_parameter), std::string("second"));
                EXPECT_EQ(co_await read_sql_cached(executor, large_parameter), std::string("first"));
            } catch (...) {
                failure = std::current_exception();
            }
            co_await database.shutdown();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        co_await redis.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    try {
        ruvia::test::drive_backend_task(attachment, exercise());
    } catch (...) {
        ruvia::test::retire_backend_attachment(attachment);
        throw;
    }
    ruvia::test::retire_backend_attachment(attachment);
}

TEST(Ruvia, db_query_result_cache_preserves_empty_results_across_cache_hits) {
    redis_store_peer redis_peer;
    ruvia::test::backend_startup_peer database_peer(
        ruvia::test::backend_startup_peer::protocol::postgresql,
        false,
        ruvia::test::backend_startup_peer::after_startup::idle,
        std::vector<ruvia::test::backend_startup_peer::postgres_reply>({
            {.rows_ = {}, .command_ = "SELECT 0"},
            {.rows_ = std::vector<std::string>({std::string("after-invalidation")})},
        }));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            ruvia::db_client database(attachment.loop(), database_peer.config(), redis.executor(), ruvia::db_cache_config{});
            try {
                co_await database.connect();
                auto query = database.executor().repository<record>().query_builder();
                query.cache({.id_ = cache_id, .duration_ = cache_lifetime});

                // First read misses cache, hits DB (empty result), and writes an opaque entry.
                auto first = co_await query.get_raw_many();
                EXPECT_TRUE(first.empty());
                EXPECT_GT(redis_peer.key_count(), 0u);

                // Second read serves the cached empty result without consuming the second DB reply.
                auto cached = co_await query.get_raw_many();
                EXPECT_TRUE(cached.empty());

                // Invalidating the cache id forces a fresh DB read.
                co_await database.executor().query_result_cache().remove(cache_id);
                auto after = co_await query.get_raw_many();
                EXPECT_EQ(after.size(), 1u);
                if (!after.empty()) {
                    EXPECT_EQ(after[0].at("v").as<std::string>(), std::optional<std::string>("after-invalidation"));
                }
            } catch (...) {
                failure = std::current_exception();
            }
            co_await database.shutdown();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        co_await redis.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    try {
        ruvia::test::drive_backend_task(attachment, exercise());
    } catch (...) {
        ruvia::test::retire_backend_attachment(attachment);
        throw;
    }
    ruvia::test::retire_backend_attachment(attachment);
}

// Corrupt cache payloads are rejected without trusting attacker-controlled bytes,
// so a cache configured with ignore_errors_ falls back to reading the database.
TEST(Ruvia, db_query_result_cache_rejects_corrupt_entries_and_falls_back_to_database) {
    redis_store_peer redis_peer;
    redis_peer.poison_reads("corrupt-opaque-cache-payload");
    ruvia::test::backend_startup_peer database_peer(ruvia::test::backend_startup_peer::protocol::postgresql, false, ruvia::test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("fresh")})}}));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            const auto store = redis.executor();
            ruvia::db_client database(attachment.loop(), database_peer.config(), store, ruvia::db_cache_config{.ignore_errors_ = true});
            try {
                co_await database.connect();
                const std::vector<std::string> fresh({std::string("fresh")});
                EXPECT_TRUE(co_await read_many(database.executor()) == fresh);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await database.shutdown();
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        co_await redis.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    try {
        ruvia::test::drive_backend_task(attachment, exercise());
    } catch (...) {
        ruvia::test::retire_backend_attachment(attachment);
        throw;
    }
    ruvia::test::retire_backend_attachment(attachment);
}

TEST(Ruvia, db_client_shutdown_cancels_inflight_cache_without_closing_borrowed_redis) {
    redis_store_peer redis_peer;
    ruvia::test::backend_startup_peer database_peer(ruvia::test::backend_startup_peer::protocol::postgresql, false, ruvia::test::backend_startup_peer::after_startup::idle);
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            ruvia::db_client database(attachment.loop(), database_peer.config(), redis.executor(), ruvia::db_cache_config{});
            try {
                co_await database.connect();
                redis_peer.stall_next_read([&database] {
                    database.request_stop();
                });
                bool cancelled = false;
                try {
                    (void)co_await read_sql_cached(database.executor(), "cancel-cache");
                } catch (const ruvia::redis_error& error) {
                    cancelled = error.code() == ruvia::backend_error_code::cancelled || error.code() == ruvia::backend_error_code::closing;
                }
                EXPECT_TRUE(cancelled);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await database.shutdown();
            EXPECT_TRUE(!(co_await redis.executor().get("still-open")));
        } catch (...) {
            if (!failure) {
                failure = std::current_exception();
            }
        }
        co_await redis.shutdown();
        if (failure) {
            std::rethrow_exception(failure);
        }
    };
    try {
        ruvia::test::drive_backend_task(attachment, exercise());
    } catch (...) {
        ruvia::test::retire_backend_attachment(attachment);
        throw;
    }
    ruvia::test::retire_backend_attachment(attachment);
}

// An entry whose GET reply would exceed the Redis reply limit is never
// written: the result is returned uncached, and the next read of that key goes
// to the database instead of failing on an oversized reply. Smaller entries
// are still cached.
TEST(Ruvia, db_query_result_cache_skips_entries_beyond_the_redis_reply_limit) {
    using peer_type = ruvia::test::backend_startup_peer;
    redis_store_peer redis_peer;
    const std::string large(512, 'x');
    const std::string larger(513, 'y');
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string(large)})}, {.rows_ = std::vector<std::string>({std::string(larger)})}, {.rows_ = std::vector<std::string>({std::string("small")})}}));
    auto scenario = [&](ruvia::db_client& database, ruvia::redis_executor&) -> ruvia::task<void> {
        const auto executor = database.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        EXPECT_EQ(co_await read_sql_cached(executor, "large"), large);
        EXPECT_EQ(redis_peer.key_count(), std::size_t{0});
        EXPECT_EQ(co_await read_sql_cached(executor, "large"), larger);
        EXPECT_EQ(co_await read_sql_cached(executor, "small"), std::string("small"));
        EXPECT_EQ(co_await read_sql_cached(executor, "small"), std::string("small"));
        EXPECT_EQ(redis_peer.key_count(), std::size_t{1});
    };
    query_cache_test::run_with_query_cache(redis_peer, database_peer.config(), scenario, std::size_t{256});
}

TEST(Ruvia, db_query_result_cache_expires_without_renewing_a_hit) {
    using peer_type = ruvia::test::backend_startup_peer;
    redis_store_peer redis_peer;
    constexpr auto original = "海🌊";
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.rows_ = {original, "", ""}, .null_rows_ = {false, true, false}, .command_ = "SELECT 3"},
            {.rows_ = {"fresh"}}});
    auto scenario = [&](ruvia::db_client& database, ruvia::redis_executor&) -> ruvia::task<void> {
        const auto executor = database.executor();
        auto query = executor.repository<record>().query_builder();
        query.cache({.id_ = cache_id, .duration_ = cache_lifetime});
        const auto first = co_await query.get_raw_many();
        EXPECT_EQ(first.size(), std::size_t{3});

        redis_peer.advance_time(cache_lifetime / 2);
        const auto hit = co_await query.get_raw_many();
        EXPECT_EQ(hit.size(), std::size_t{3});
        if (hit.size() == 3) {
            EXPECT_EQ(hit[0].at("v").as<std::string_view>().value(), original);
            EXPECT_TRUE(hit[1].at("v").is_null());
            EXPECT_EQ(hit[2].at("v").as<std::string_view>().value(), "");
        }

        redis_peer.advance_time(cache_lifetime / 2);
        const auto fresh = co_await query.get_raw_many();
        EXPECT_EQ(fresh.size(), std::size_t{1});
        if (fresh.size() == 1) {
            EXPECT_EQ(fresh[0].at("v").as<std::string_view>().value(), "fresh");
        }
    };
    query_cache_test::run_with_query_cache(redis_peer, database_peer.config(), scenario);
}

TEST(Ruvia, redis_query_cache_store_clears_only_the_literal_prefix) {
    using peer_type = ruvia::test::backend_startup_peer;
    redis_store_peer redis_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false);
    auto scenario = [](ruvia::db_client&, ruvia::redis_executor& redis) -> ruvia::task<void> {
        const auto store = ruvia::make_redis_query_cache_store(redis);
        constexpr std::string_view prefix = R"(tenant?[*]\:)";
        const std::string matching = std::string(prefix) + "item";
        constexpr std::string_view unrelated = R"(tenantA[*]\:item)";
        EXPECT_TRUE(co_await store->set(matching, "matching", cache_lifetime, {}));
        EXPECT_TRUE(co_await store->set(unrelated, "untouched", cache_lifetime, {}));
        co_await store->clear_prefix(prefix, {});
        EXPECT_FALSE((co_await store->get(matching, {})).has_value());
        EXPECT_EQ(co_await store->get(unrelated, {}), "untouched");
    };
    query_cache_test::run_with_query_cache(redis_peer, database_peer.config(), scenario);
}

TEST(Ruvia, redis_query_cache_store_distinguishes_script_errors_from_generation_conflicts) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const auto& [reply, code] : {std::pair{"-ERR script rejected\r\n", backend_error_code::command_failed}, std::pair{"+OK\r\n", backend_error_code::protocol_error}, std::pair{":2\r\n", backend_error_code::protocol_error}}) {
        SCOPED_TRACE(reply);
        redis_store_peer redis_peer{std::string(reply)};
        peer_type database_peer(peer_type::protocol::postgresql, false);
        auto scenario = [&](db_client&, redis_executor& redis) -> task<void> {
            const auto store = make_redis_query_cache_store(redis);
            const std::string_view keys[]{"generation"};
            const db_cache_generation_expectation expected[]{{keys[0], 0}};
            try {
                co_await store->advance_generations(keys);
                ADD_FAILURE() << "invalidation reported success";
            } catch (const redis_error& error) {
                EXPECT_EQ(error.code(), code);
            }
            try {
                (void)co_await store->compare_and_set("entry", "value", cache_lifetime, expected);
                ADD_FAILURE() << "invalid CAS reply reported as a generation conflict or success";
            } catch (const redis_error& error) {
                EXPECT_EQ(error.code(), code);
            }
        };
        run_with_query_cache(redis_peer, database_peer.config(), scenario);
    }
}

TEST(Ruvia, db_query_result_cache_clear_rejects_another_clients_cold_fill) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    redis_store_peer redis_peer;
    peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{
        {{.rows_ = {"stale"}, .deferred_ = true}, {.rows_ = {"fresh"}}}, {}
    });
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    redis_client redis(attachment.loop(), {.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    test::drive_backend_client(attachment, redis, [&](redis_client& connected) -> task<void> {
        db_client reader(attachment.loop(), peer.config(), connected.executor(), db_cache_config{});
        db_client clearer(attachment.loop(), peer.config(), connected.executor(), db_cache_config{});
        auto exercise_reader = [&](db_client&) -> task<void> {
            auto exercise_clearer = [&](db_client&) -> task<void> {
                read_outcome before;
                const auto db = reader.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                task_group reads(reader.worker());
                reads.spawn(read_sql_into(db, "same", before));
                co_await wait_until(reader.worker(), [&] {
                    return !peer.postgres_parses().empty();
                });
                // The other client has no local fill to detach. Only the
                // backing store can reject the stale result once released.
                const auto cache = clearer.executor().query_result_cache();
                co_await cache.invalidate_tags("records");
                const auto generations = co_await connected.executor().scan({.match_ = "ruvia:qc:*", .count_ = 256});
                co_await cache.clear();
                EXPECT_EQ(generations.entries().size(), 1U);
                for (const auto& table_generation : generations.entries()) {
                    EXPECT_EQ(co_await connected.executor().get(table_generation), "1");
                }
                peer.release_replies();
                co_await reads.join();
                EXPECT_EQ(before.value_, "stale");
                EXPECT_EQ(co_await read_sql_cached(db, "same"), "fresh");
                EXPECT_EQ(co_await read_sql_cached(db, "same"), "fresh");
            };
            co_await test::exercise_backend_client(clearer, exercise_clearer);
        };
        co_await test::exercise_backend_client(reader, exercise_reader);
    });
}

// Concurrent misses of one key on one worker run the statement once: the
// first reader queries the database and the others take its result.
TEST(Ruvia, db_query_result_cache_coalesces_concurrent_misses_of_one_key) {
    using peer_type = ruvia::test::backend_startup_peer;
    redis_store_peer redis_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("first")}), .deferred_ = true}}));
    std::array<query_cache_test::read_outcome, 3> outcomes;
    auto scenario = [&](ruvia::db_client& database, ruvia::redis_executor& store) -> ruvia::task<void> {
        const auto executor = database.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        ruvia::task_group readers(database.worker());
        for (auto& outcome : outcomes) {
            readers.spawn(query_cache_test::read_sql_into(executor, "same", outcome));
        }
        co_await query_cache_test::wait_until(database.worker(), [&] {
            return database_peer.postgres_parses().size() == 1;
        });
        // Redis answers in order on its one connection: once this reply is in,
        // every reader has seen its miss.
        (void)co_await store.get("barrier");
        database_peer.release_replies();
        co_await readers.join();
    };
    query_cache_test::run_with_query_cache(redis_peer, database_peer.config(), scenario);
    for (const auto& outcome : outcomes) {
        EXPECT_TRUE(!outcome.error_.has_value());
        EXPECT_TRUE(outcome.value_ == "first");
    }
    EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{1});
    EXPECT_EQ(redis_peer.key_count(), std::size_t{1});
}

// A cancelled leader ends its fill without a result: the reader waiting for it
// reads the cache again and runs the statement itself. The leader's abandoned
// statement takes its connection with it, so the takeover connects anew.
TEST(Ruvia, db_query_result_cache_waiter_takes_over_from_a_cancelled_leader) {
    using peer_type = ruvia::test::backend_startup_peer;
    redis_store_peer redis_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("abandoned")}), .deferred_ = true}, {.rows_ = std::vector<std::string>({std::string("taken over")})}}));
    query_cache_test::read_outcome leader;
    query_cache_test::read_outcome waiter;
    auto scenario = [&](ruvia::db_client& database, ruvia::redis_executor& store) -> ruvia::task<void> {
        const auto executor = database.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        ruvia::stop_source stop;
        ruvia::task_group readers(database.worker());
        readers.spawn(query_cache_test::read_sql_into(executor.with_options({.timeout_ = std::chrono::seconds(5), .stop_token_ = stop.token()}), "same", leader));
        readers.spawn(query_cache_test::read_sql_into(executor, "same", waiter));
        co_await query_cache_test::wait_until(database.worker(), [&] {
            return database_peer.postgres_parses().size() == 1;
        });
        (void)co_await store.get("barrier");
        stop.request_stop();
        co_await query_cache_test::wait_until(database.worker(), [&] {
            return leader.done_;
        });
        database_peer.release_replies();
        co_await readers.join();
    };
    query_cache_test::run_with_query_cache(redis_peer, database_peer.config(), scenario);
    EXPECT_TRUE(leader.error_ == ruvia::backend_error_code::cancelled);
    EXPECT_TRUE(!waiter.error_.has_value());
    EXPECT_TRUE(waiter.value_ == "taken over");
    EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{2});
    EXPECT_EQ(database_peer.startups(), std::size_t{2});
}

// Waiting for another reader's fill is bounded by the waiter's own timeout,
// whatever the leader's.
TEST(Ruvia, db_query_result_cache_waiter_is_bounded_by_its_own_timeout) {
    using peer_type = ruvia::test::backend_startup_peer;
    redis_store_peer redis_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("first")}), .deferred_ = true}}));
    query_cache_test::read_outcome leader;
    query_cache_test::read_outcome waiter;
    bool waiter_finished_first = false;
    auto scenario = [&](ruvia::db_client& database, ruvia::redis_executor&) -> ruvia::task<void> {
        const auto executor = database.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        ruvia::task_group readers(database.worker());
        readers.spawn(query_cache_test::read_sql_into(executor, "same", leader));
        readers.spawn(query_cache_test::read_sql_into(executor.with_options({.timeout_ = std::chrono::milliseconds(100)}), "same", waiter));
        co_await query_cache_test::wait_until(database.worker(), [&] {
            return waiter.done_;
        });
        waiter_finished_first = !leader.done_;
        database_peer.release_replies();
        co_await readers.join();
    };
    query_cache_test::run_with_query_cache(redis_peer, database_peer.config(), scenario);
    EXPECT_TRUE(waiter_finished_first);
    EXPECT_TRUE(waiter.error_ == ruvia::backend_error_code::timeout);
    EXPECT_TRUE(!leader.error_.has_value());
    EXPECT_TRUE(leader.value_ == "first");
    EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{1});
}

// remove() detaches the fills of its keys on this worker: a reader arriving
// after it runs its own statement instead of taking the result of a fill that
// started before the removal.
TEST(Ruvia, db_query_result_cache_remove_detaches_inflight_fills) {
    using peer_type = ruvia::test::backend_startup_peer;
    redis_store_peer redis_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("stale")}), .deferred_ = true}, {.rows_ = std::vector<std::string>({std::string("fresh")})}}));
    query_cache_test::read_outcome before;
    query_cache_test::read_outcome after;
    auto scenario = [&](ruvia::db_client& database, ruvia::redis_executor& store) -> ruvia::task<void> {
        const auto executor = database.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        ruvia::task_group readers(database.worker());
        readers.spawn(query_cache_test::read_many_into(executor, before));
        co_await query_cache_test::wait_until(database.worker(), [&] {
            return database_peer.postgres_parses().size() == 1;
        });
        co_await executor.query_result_cache().remove(cache_id);
        readers.spawn(query_cache_test::read_many_into(executor, after));
        (void)co_await store.get("barrier");
        database_peer.release_replies();
        co_await readers.join();
        // A third read must hit "fresh", proving the detached "stale" fill did not overwrite Redis.
        EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({std::string("fresh")}));
    };
    query_cache_test::run_with_query_cache(redis_peer, database_peer.config(), scenario);
    EXPECT_TRUE(!before.error_.has_value());
    EXPECT_TRUE(before.value_ == "stale");
    EXPECT_TRUE(!after.error_.has_value());
    EXPECT_TRUE(after.value_ == "fresh");
    EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{2});
}
#endif  // defined(RUVIA_ENABLE_POSTGRESQL) && defined(RUVIA_ENABLE_REDIS)

class memory_query_cache_store final : public ruvia::db_query_cache_store {
public:
    explicit memory_query_cache_store(std::optional<std::size_t> max_entry_bytes = std::nullopt) noexcept :
        max_entry_bytes_(max_entry_bytes) {}

    ruvia::task<std::optional<std::string>> get(std::string_view key, ruvia::operation_options) override {
        ++get_count_;
        const auto it = entries_.find(key);
        if (it == entries_.end()) {
            co_return std::nullopt;
        }
        co_return it->second;
    }

    ruvia::task<bool> set(std::string_view key, std::string_view value, std::chrono::milliseconds ttl, ruvia::operation_options) override {
        ++set_count_;
        if (ttl.count() <= 0) {
            throw std::invalid_argument("cache ttl must be positive");
        }
        std::string owned_key(key);
        std::string owned_value(value);
        if (before_next_set_) {
            auto before_set = std::exchange(before_next_set_, {});
            co_await before_set();
        }
        entries_[std::move(owned_key)] = std::move(owned_value);
        co_return true;
    }

    ruvia::task<void> remove(std::string_view key, ruvia::operation_options) override {
        ++remove_count_;
        std::string owned_key(key);
        if (before_next_remove_) {
            auto before_remove = std::exchange(before_next_remove_, {});
            co_await before_remove();
        }
        if (const auto it = entries_.find(owned_key); it != entries_.end()) {
            entries_.erase(it);
        }
        co_return;
    }

    ruvia::task<void> clear_prefix(std::string_view prefix, ruvia::operation_options) override {
        for (auto it = entries_.begin(); it != entries_.end();) {
            if (it->first.starts_with(prefix)) {
                it = entries_.erase(it);
            } else {
                ++it;
            }
        }
        co_return;
    }

    [[nodiscard]] bool accepts_entry_size(std::size_t encoded_bytes) const noexcept override {
        return !max_entry_bytes_.has_value() || encoded_bytes <= *max_entry_bytes_;
    }

    ruvia::task<std::vector<std::uint64_t>> get_generations(std::span<const std::string_view> generation_keys, ruvia::operation_options) override {
        if (std::exchange(fail_next_generation_read_, false)) {
            throw std::runtime_error("cache generations unavailable");
        }
        std::vector<std::uint64_t> result;
        result.reserve(generation_keys.size());
        for (const auto key : generation_keys) {
            const auto it = generations_.find(key);
            result.push_back(it == generations_.end() ? 0 : it->second);
        }
        co_return result;
    }

    ruvia::task<bool> compare_and_set(
        std::string_view key,
        std::string_view value,
        std::chrono::milliseconds ttl,
        std::span<const ruvia::db_cache_generation_expectation> expected_generations,
        ruvia::operation_options) override {
        ++set_count_;
        if (ttl.count() <= 0) {
            throw std::invalid_argument("cache ttl must be positive");
        }
        std::string owned_key(key);
        std::string owned_value(value);
        std::vector<std::pair<std::string, std::uint64_t>> expected;
        expected.reserve(expected_generations.size());
        for (const auto& item : expected_generations) {
            expected.emplace_back(std::string(item.generation_key_), item.expected_generation_);
        }
        if (before_next_set_) {
            auto before_set = std::exchange(before_next_set_, {});
            co_await before_set();
        }
        for (const auto& [gen_key, expected_gen] : expected) {
            const auto it = generations_.find(gen_key);
            const std::uint64_t current = it == generations_.end() ? 0 : it->second;
            if (current != expected_gen) {
                co_return false;
            }
        }
        entries_[std::move(owned_key)] = std::move(owned_value);
        if (after_next_cas_) {
            auto after_cas = std::exchange(after_next_cas_, {});
            co_await after_cas();
        }
        co_return true;
    }

    ruvia::task<void> advance_generations(std::span<const std::string_view> generation_keys, ruvia::operation_options options) override {
        if (before_next_advance_) {
            auto before = std::exchange(before_next_advance_, {});
            before(options);
        }
        for (const auto key : generation_keys) {
            const auto it = generations_.find(key);
            if (it == generations_.end()) {
                generations_.emplace(std::string(key), 1);
            } else {
                ++it->second;
            }
        }
        co_return;
    }

    void set_max_entry_bytes(std::optional<std::size_t> limit) noexcept {
        max_entry_bytes_ = limit;
    }

    ruvia::move_only_function<ruvia::task<void>()> before_next_set_;
    ruvia::move_only_function<ruvia::task<void>()> before_next_remove_;
    ruvia::move_only_function<ruvia::task<void>()> after_next_cas_;
    ruvia::move_only_function<void(const ruvia::operation_options&)> before_next_advance_;
    bool fail_next_generation_read_{false};
    std::map<std::string, std::string, std::less<>> entries_{};
    std::map<std::string, std::uint64_t, std::less<>> generations_{};
    std::optional<std::size_t> max_entry_bytes_{};
    std::size_t get_count_{0};
    std::size_t set_count_{0};
    std::size_t remove_count_{0};
};

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_result_cache_waiters_respect_remote_invalidation) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    enum class path : std::uint8_t { rejected_cas,
        oversized,
        missing_snapshot,
        delayed_cas_reply };
    for (const auto interleaving : {path::rejected_cas, path::oversized, path::missing_snapshot, path::delayed_cas_reply}) {
        SCOPED_TRACE(static_cast<int>(interleaving));
        peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{
            {{.rows_ = {"old"}, .deferred_ = true}, {.rows_ = {"new"}}}, {}
        });
        decltype(auto) io = test::new_test_io_context();
        event_loop_attachment attachment(io);
        auto store = std::make_shared<memory_query_cache_store>();
        if (interleaving == path::oversized) {
            store->set_max_entry_bytes(0);
        }
        store->fail_next_generation_read_ = interleaving == path::missing_snapshot;
        db_client reader(attachment.loop(), peer.config(), store, db_cache_config{.ignore_errors_ = interleaving == path::missing_snapshot});
        db_client writer(attachment.loop(), peer.config(), store, db_cache_config{});
        test::drive_backend_client(attachment, reader, [&](db_client&) -> task<void> {
            auto exercise = [&](db_client&) -> task<void> {
                const auto db = reader.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                const auto cache = writer.executor().query_result_cache();
                read_outcome leader, early, after_invalidation;
                stop_source release_cas;
                bool cas_pending = false;
                auto hold_cas = [&]() -> task<void> {
                    cas_pending = true;
                    (void)co_await sleep_for(reader.worker(), std::chrono::seconds(5), release_cas.token());
                };
                task_group reads(reader.worker());
                reads.spawn(read_many_into(db, leader));
                co_await wait_until(reader.worker(), [&] {
                    return !peer.postgres_parses().empty();
                });
                if (interleaving == path::delayed_cas_reply) {
                    // The CAS succeeds, but the leader has not received its
                    // reply when invalidation and a subsequent read finish lookup.
                    reads.spawn(read_many_into(db, early));
                    co_await wait_until(reader.worker(), [&] {
                        return store->get_count_ == 2;
                    });
                    store->after_next_cas_ = hold_cas;
                    peer.release_replies();
                    co_await wait_until(reader.worker(), [&] {
                        return cas_pending;
                    });
                } else if (interleaving == path::rejected_cas) {
                    store->before_next_set_ = hold_cas;
                }
                co_await cache.invalidate_tags("records");
                const auto gets = store->get_count_;
                reads.spawn(read_many_into(db, after_invalidation));
                co_await wait_until(reader.worker(), [&] {
                    return store->get_count_ > gets;
                });
                if (interleaving != path::delayed_cas_reply) {
                    peer.release_replies();
                    if (interleaving == path::rejected_cas) {
                        co_await wait_until(reader.worker(), [&] {
                            return cas_pending;
                        });
                    }
                }
                release_cas.request_stop();
                co_await reads.join();
                EXPECT_EQ(leader.value_, "old");
                EXPECT_EQ(after_invalidation.value_, "new");
            };
            co_await test::exercise_backend_client(writer, exercise);
        });
    }
}
#endif

template <typename callback_type>
void run_cached_client(const ruvia::db_config& config, callback_type&& callback) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(io);
    ruvia::db_client client(attachment.loop(), config, std::make_shared<memory_query_cache_store>(), ruvia::db_cache_config{});
    ruvia::test::drive_backend_client(attachment, client, std::forward<callback_type>(callback));
}

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_query_result_cache_preserves_mariadb_timestamp_precision) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    constexpr std::uint8_t timestamp_type = 7;
    // Same instant (2024-04-18 at midnight), different declared TIMESTAMP precision.
    const std::string midnight("\x04\xe8\x07\x04\x12", 5);
    peer_type peer(std::vector<peer_type::maria_reply>{
                       {.columns_ = {{.name_ = "whole", .type_ = timestamp_type}, {.name_ = "fractional", .type_ = timestamp_type, .decimals_ = 4}},
                           .binary_rows_ = {{midnight, midnight}}}
                   },
        peer_type::after_startup::idle);
    const auto config = peer.config(db_driver::mariadb);
    run_cached_client(config, [&](db_client& connected) -> task<void> {
        db_query query;
        query.select(db_selection::star()).from("records").where(record::column<"v">() == "key").cache({.duration_ = cache_lifetime});
        const auto check = [](const db_rows& rows) {
            ASSERT_EQ(rows.size(), 1U);
            EXPECT_EQ(rows.front().at("whole").type(), db_value_type::utc_microseconds);
            EXPECT_EQ(rows.front().at("whole").as<std::string>(), "2024-04-18T00:00:00Z");
            EXPECT_EQ(rows.front().at("fractional").type(), db_value_type::utc_microseconds);
            EXPECT_EQ(rows.front().at("fractional").as<std::string>(), "2024-04-18T00:00:00.0000Z");
        };
        check(co_await connected.executor().query(query));
        check(co_await connected.executor().query(query));
    });
}

TEST(Ruvia, db_query_result_cache_mariadb_executable_comments_invalidate_reads) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(std::vector<peer_type::maria_reply>{{.rows_ = {"original"}}, {.column_ = "", .affected_rows_ = 1}, {.rows_ = {"first"}}, {.column_ = "", .affected_rows_ = 1}, {.rows_ = {"second"}}},
        peer_type::after_startup::idle);
    auto config = peer.config(db_driver::mariadb);
    config.statement_policy_ = db_statement_policy::unnamed_one_shot;
    run_cached_client(config, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        EXPECT_EQ(co_await read_one(db), "original");
        (void)co_await db.execute("/*!100000 UPDATE records SET v = 'first' */");
        EXPECT_EQ(co_await read_one(db), "first");
        (void)co_await db.execute("/*M!100000 UPDATE records SET v = 'second' */");
        EXPECT_EQ(co_await read_one(db), "second");
    });
}

TEST(Ruvia, db_query_result_cache_mariadb_single_write_respects_server_commit) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const bool prepared : {false, true}) {
        for (const bool lost_reply : {false, true}) {
            SCOPED_TRACE(prepared);
            SCOPED_TRACE(lost_reply);
            peer_type::maria_reply write{.column_ = "", .drop_ = lost_reply};
            if (!lost_reply) {
                write.error_ = "unknown column";
                write.code_ = 1054;
                write.sql_state_ = "42S22";
                write.prepare_fails_ = prepared;
            }
            peer_type peer(std::vector<peer_type::maria_reply>{{.rows_ = {"old"}}, std::move(write), {.rows_ = {"fresh database read"}}},
                peer_type::after_startup::reaccept);
            auto config = peer.config(db_driver::mariadb);
            config.statement_policy_ = db_statement_policy::unnamed_one_shot;
            run_cached_client(config, [&](db_client& connected) -> task<void> {
                const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                EXPECT_EQ(co_await read_one(db), "old");
                try {
                    if (prepared) {
                        (void)co_await db.execute("UPDATE records SET v = ?", "new");
                    } else {
                        (void)co_await db.execute("UPDATE records SET v = 'new'");
                    }
                    ADD_FAILURE() << "the write unexpectedly returned a result";
                } catch (const db_error& error) {
                    if (lost_reply) {
                        EXPECT_EQ(error.code(), backend_error_code::io_error);
                    } else {
                        EXPECT_EQ(error.code(), backend_error_code::command_failed);
                        EXPECT_EQ(error.vendor_code(), 1054);
                        EXPECT_EQ(error.sqlstate(), "42S22");
                        EXPECT_EQ(error.server_message(), "unknown column");
                    }
                }
                EXPECT_EQ(co_await read_one(db), lost_reply ? "fresh database read" : "old");
            });
        }
    }
}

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

TEST(Ruvia, db_query_result_cache_mariadb_failed_batch_invalidates_a_later_queued_write) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(std::vector<peer_type::maria_reply>{
                       {.rows_ = {"old"}}, {.error_ = "missing table", .code_ = 1146, .sql_state_ = "42S02", .batch_ = 2},
                       {.column_ = "", .affected_rows_ = 1}, {.rows_ = {"new"}}
                   },
        peer_type::after_startup::idle);
    auto config = peer.config(db_driver::mariadb);
    config.statement_policy_ = db_statement_policy::unnamed_one_shot;
    run_cached_client(config, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        EXPECT_EQ(co_await read_one(db), "old");
        auto batch = db.pipeline();
        batch.query("SELECT v FROM missing").execute("UPDATE records SET v = 'new'");
        EXPECT_THROW((void)co_await batch.flush(), db_error);
        EXPECT_EQ(co_await read_one(db), "new");
    });
}

TEST(Ruvia, db_query_result_cache_mariadb_recovered_batch_invalidates_only_on_commit) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const bool commit : {false, true}) {
        SCOPED_TRACE(commit ? "commit" : "rollback");
        std::vector<peer_type::maria_reply> replies{
            {.rows_ = {"old"}}, {.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 3},
            {.column_ = "", .affected_rows_ = 1, .status_ = 3, .batch_ = 2}, {.error_ = "missing table"},
            {.rows_ = {"1"}, .status_ = 3}, {.column_ = ""}
        };
        if (commit) {
            replies.push_back({.rows_ = {"new"}});
        }
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        auto config = peer.config(db_driver::mariadb);
        config.statement_policy_ = db_statement_policy::unnamed_one_shot;
        run_cached_client(config, [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                co_await tx.savepoint("recovery");
                auto batch = tx.pipeline();
                batch.execute("UPDATE records SET v = 'new'").query("SELECT v FROM missing");
                EXPECT_THROW((void)co_await batch.flush(), db_error);
                EXPECT_EQ(co_await read_one(db), "old");
                if (!commit) {
                    co_await tx.rollback();
                }
            });
            EXPECT_EQ(co_await read_one(db), commit ? "new" : "old");
        });
    }
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_result_cache_postgresql_single_write_respects_server_commit) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    enum class outcome {
        wrong_query_shape,
        wrong_execute_shape,
        write_rejected,
        sync_rejected,
        lost_sync,
    };
    for (const auto path : {outcome::wrong_query_shape, outcome::wrong_execute_shape, outcome::write_rejected, outcome::sync_rejected, outcome::lost_sync}) {
        SCOPED_TRACE(static_cast<int>(path));
        constexpr std::string_view update = "UPDATE records SET v = 'new'";
        peer_type::postgres_reply write{.column_ = "", .command_ = "UPDATE 1"};
        if (path == outcome::wrong_execute_shape) {
            write.column_ = "v";
            write.rows_ = {"new"};
        } else if (path == outcome::write_rejected || path == outcome::sync_rejected) {
            write.error_ = "foreign key constraint";
            write.sql_state_ = "23503";
            write.sync_fails_ = path == outcome::sync_rejected;
        } else if (path == outcome::lost_sync) {
            write.disconnect_before_ready_ = true;
        }
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
            {{.rows_ = {"old"}}, std::move(write), {.rows_ = {"new"}}});
        run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            switch (path) {
                case outcome::wrong_query_shape:
                    EXPECT_THROW((void)co_await db.query(update), std::invalid_argument);
                    break;
                case outcome::wrong_execute_shape:
                    EXPECT_THROW((void)co_await db.execute("UPDATE records SET v = 'new' RETURNING v"), std::invalid_argument);
                    break;
                case outcome::write_rejected:
                case outcome::sync_rejected:
                case outcome::lost_sync:
                    EXPECT_THROW((void)co_await db.execute(update), db_error);
                    break;
            }
            const bool rejected = path == outcome::write_rejected || path == outcome::sync_rejected;
            EXPECT_EQ(co_await read_one(db), rejected ? "old" : "new");
        });
    }
}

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

TEST(Ruvia, db_query_result_cache_postgresql_batch_respects_server_commit) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const bool rollback : {false, true}) {
        SCOPED_TRACE(rollback ? "statement rejected" : "committed but wrong result shape");
        std::vector<peer_type::postgres_reply> replies{{.rows_ = {"old"}}};
        if (rollback) {
            replies.push_back({.error_ = "update rejected"});
        } else {
            replies.push_back({.column_ = "", .command_ = "UPDATE 1"});
            replies.push_back({.rows_ = {"new"}});
        }
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "old");
            auto batch = db.pipeline();
            batch.query("UPDATE records SET v = 'new'");
            if (rollback) {
                EXPECT_THROW((void)co_await batch.flush(), db_error);
            } else {
                EXPECT_THROW((void)co_await batch.flush(), std::invalid_argument);
            }
            EXPECT_EQ(co_await read_one(db), rollback ? "old" : "new");
        });
    }
}

TEST(Ruvia, db_query_result_cache_postgresql_cancelled_batch_invalidates_possible_commit) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
        {{.rows_ = {"old"}}, {.column_ = "", .command_ = "UPDATE 1", .deferred_ = true, .ready_after_hold_ = true}, {.rows_ = {"new"}}});
    run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        EXPECT_EQ(co_await read_one(db), "old");
        stop_source stop;
        auto cancel_after_send = [&]() -> task<void> {
            co_await wait_until(connected.worker(), [&] {
                return peer.postgres_parses().size() == 2U;
            });
            stop.request_stop();
        };
        auto batch = db.pipeline();
        batch.execute("UPDATE records SET v = 'new'");
        task_group watcher(connected.worker());
        watcher.spawn(cancel_after_send());
        std::exception_ptr failure;
        try {
            (void)co_await batch.flush({.stop_token_ = stop.token()});
            ADD_FAILURE() << "batch completed without ReadyForQuery";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::cancelled);
        } catch (...) {
            failure = std::current_exception();
        }
        co_await watcher.join();
        if (failure) {
            std::rethrow_exception(failure);
        }
        peer.release_replies();
        EXPECT_EQ(co_await read_one(db), "new");
    });
}

TEST(Ruvia, db_query_result_cache_timed_out_batch_invalidates_possible_commit) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
        {{.rows_ = {"old"}}, {.column_ = "", .command_ = "UPDATE 1", .deferred_ = true, .ready_after_hold_ = true}, {.rows_ = {"new"}}});
    run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        EXPECT_EQ(co_await read_one(db), "old");
        auto batch = db.pipeline();
        batch.execute("UPDATE records SET v = 'new'");
        try {
            (void)co_await batch.flush({.timeout_ = operation_timeout(std::chrono::steady_clock::now() + std::chrono::milliseconds(100))});
            ADD_FAILURE() << "batch completed without ReadyForQuery";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::timeout);
        }
        peer.release_replies();
        EXPECT_EQ(co_await read_one(db), "new");
    });
}

TEST(Ruvia, db_query_result_cache_supports_custom_query_cache_store) {
    using peer_type = ruvia::test::backend_startup_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        std::vector<peer_type::postgres_reply>({
            {.rows_ = std::vector<std::string>({std::string("first"), std::string("second")})},
            {.rows_ = std::vector<std::string>({std::string("after-remove")})},
            {.rows_ = std::vector<std::string>({std::string("after-clear")})},
            {.rows_ = std::vector<std::string>({std::string("coalesced")}), .deferred_ = true},
            {.rows_ = std::vector<std::string>({std::string(128, 'z')})},
            {.rows_ = std::vector<std::string>({std::string("uncached-again")})},
        }));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    auto store = std::make_shared<query_cache_test::memory_query_cache_store>();

    EXPECT_THROW((void)ruvia::db_client(attachment.loop(), database_peer.config(), std::shared_ptr<ruvia::db_query_cache_store>{}, ruvia::db_cache_config{}), std::invalid_argument);

    ruvia::db_client database(attachment.loop(), database_peer.config(), store, ruvia::db_cache_config{});
    ruvia::test::drive_backend_client(attachment, database, [&](ruvia::db_client& connected) -> ruvia::task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        const std::vector<std::string> first_rows({std::string("first"), std::string("second")});
        EXPECT_EQ(co_await read_many(executor), first_rows);
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{1});
        EXPECT_EQ(store->set_count_, std::size_t{1});

        // Second read is served from the custom store without touching the database.
        EXPECT_EQ(co_await read_many(executor), first_rows);
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{1});

        // remove() invalidates each shape key in the custom store.
        co_await executor.query_result_cache().remove(cache_id);
        EXPECT_EQ(store->remove_count_, std::size_t{4});
        EXPECT_TRUE(store->entries_.empty());
        EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({std::string("after-remove")}));
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{2});

        // clear() invokes clear_prefix() on the custom store.
        // The third execution of read_many reuses the prepared statement cached on its second run.
        co_await executor.query_result_cache().clear();
        EXPECT_TRUE(store->entries_.empty());
        EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({std::string("after-clear")}));
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{2});

        // Concurrent misses still share a database result when the store cannot retain it.
        store->set_max_entry_bytes(std::size_t{0});
        const auto sets_before_coalescing = store->set_count_;
        const auto gets_before = store->get_count_;
        std::array<query_cache_test::read_outcome, 3> outcomes;
        ruvia::task_group readers(connected.worker());
        for (auto& outcome : outcomes) {
            readers.spawn(query_cache_test::read_sql_into(executor, "coalesce-key", outcome));
        }
        co_await query_cache_test::wait_until(connected.worker(), [&] {
            return store->get_count_ >= gets_before + 3 && database_peer.postgres_parses().size() == 3;
        });
        database_peer.release_replies();
        co_await readers.join();
        for (const auto& outcome : outcomes) {
            EXPECT_FALSE(outcome.error_.has_value());
            EXPECT_EQ(outcome.value_, "coalesced");
        }
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{3});
        EXPECT_EQ(store->set_count_, sets_before_coalescing);

        // accepts_entry_size() returning false skips storing the oversized entry.
        // Second read_sql_cached prepares the statement (parse #4); third reuses it.
        store->set_max_entry_bytes(std::size_t{64});
        const auto sets_before = store->set_count_;
        EXPECT_EQ(co_await read_sql_cached(executor, "oversized"), std::string(128, 'z'));
        EXPECT_EQ(store->set_count_, sets_before);
        EXPECT_EQ(co_await read_sql_cached(executor, "oversized"), "uncached-again");
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{4});

        // remove() shares one deadline across every shape key instead of
        // repeating the initial timeout on each custom-store remove() call.
        const auto removes_before_timeout = store->remove_count_;
        store->before_next_remove_ = [worker = connected.worker()]() -> ruvia::task<void> {
            (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(40));
        };
        bool remove_timed_out = false;
        try {
            co_await connected.executor().with_options({.timeout_ = std::chrono::milliseconds(15)}).query_result_cache().remove(cache_id);
        } catch (const ruvia::db_error& error) {
            remove_timed_out = error.code() == ruvia::backend_error_code::timeout;
        }
        EXPECT_TRUE(remove_timed_out);
        EXPECT_EQ(store->remove_count_, removes_before_timeout + 1U);
    });
}

TEST(Ruvia, db_query_result_cache_owns_explicit_tags_for_rows_and_count) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.rows_ = {"untagged"}}, {.rows_ = {"tagged"}}, {.column_ = "count", .rows_ = {"4"}},
            {.rows_ = {"refreshed"}}, {.column_ = "count", .rows_ = {"5"}}});
    run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        EXPECT_EQ(co_await read_many(db), std::vector<std::string>{"untagged"});
        auto prepare = [&] {
            auto builder = db.repository<record>().query_builder();
            std::string tag = "Dashboard";
            const std::string_view tags[]{tag, tag, ""};
            builder.cache({.id_ = cache_id, .duration_ = cache_lifetime, .tags_ = tags});
            tag[0] = 'X';
            return builder.get_many_and_count();
        };
        auto check = [&](std::string_view value, std::uint64_t count) -> task<void> {
            const auto [rows, total] = co_await prepare();
            EXPECT_EQ(rows.size(), 1U);
            if (!rows.empty()) {
                EXPECT_EQ(std::string_view(rows[0].get<"v">()), value);
            }
            EXPECT_EQ(total, count);
        };
        co_await check("tagged", 4);
        co_await db.query_result_cache().invalidate_tags("unrelated");
        co_await check("tagged", 4);
        co_await db.query_result_cache().invalidate_tags("dashboard");
        co_await check("refreshed", 5);
    });
}

TEST(Ruvia, db_query_result_cache_refuses_ambiguous_sql_even_with_explicit_tags) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"uncached"}}});
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    auto store = std::make_shared<query_cache_test::memory_query_cache_store>();
    db_client client(attachment.loop(), peer.config(), store, db_cache_config{});
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        db_query query;
        query.select(db_expr::raw_sql("U&'uncacheable'")).from("records");
        constexpr std::array explicit_tags{std::string_view{"records"}};
        query.cache({.id_ = "ambiguous", .duration_ = query_cache_test::cache_lifetime, .tags_ = explicit_tags});

        const auto rows = co_await connected.executor().query(query);
        EXPECT_EQ(rows.size(), std::size_t{1});
        EXPECT_EQ(store->set_count_, std::size_t{0});
    });
}

TEST(Ruvia, db_query_result_cache_tracks_cte_sources_and_all_truncate_targets) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.rows_ = {"original"}}, {.rows_ = {"updated"}}, {.column_ = "", .command_ = "TRUNCATE TABLE"}, {.rows_ = {"truncated"}}});
    run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        db_query body, next;
        pg_query query;
        body.select(db_selection::star()).from("records");
        next.select(db_selection::star()).from("seed");
        const borrowed_text columns[]{"v"};
        query.with("seed", body, {.materialization_ = pg_materialization::not_materialized, .columns_ = columns})
            .with("branch", next)
            .select(db_selection::star())
            .from("branch")
            .cache({.duration_ = cache_lifetime});
        auto read = [&]() -> task<std::string> {
            const auto rows = co_await db.query(query);
            co_return rows.front()[0].as<std::string>().value();
        };
        EXPECT_EQ(co_await read(), "original");
        co_await db.query_result_cache().invalidate_tags("seed", "branch");
        EXPECT_EQ(co_await read(), "original");
        co_await db.query_result_cache().invalidate_tags("records");
        EXPECT_EQ(co_await read(), "updated");
        (void)co_await db.execute("TRUNCATE TABLE ONLY archived, ONLY public.records");
        EXPECT_EQ(co_await read(), "truncated");
    });
}

TEST(Ruvia, db_query_result_cache_does_not_open_legacy_entry_keys) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.rows_ = {"old-id"}}, {.rows_ = {"new-id"}}, {.rows_ = {"old-sql"}}, {.rows_ = {"new-sql"}}});
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    const auto store = std::make_shared<memory_query_cache_store>();
    db_client client(attachment.loop(), peer.config(), store, db_cache_config{});
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor();
        co_await db.query_result_cache().invalidate_tags("anchor");
        if (store->generations_.empty()) {
            ADD_FAILURE() << "the namespace generation key was not recorded";
            co_return;
        }
        const auto& counter = store->generations_.begin()->first;
        const auto prefix = counter.substr(0, counter.size() - std::string_view("gen:anchor").size());
        auto install_legacy = [&](std::string_view old_kind) {
            ASSERT_EQ(store->entries_.size(), 1U);
            const auto& current = store->entries_.begin()->first;
            auto legacy = prefix;
            legacy.append(old_kind).append(current, current.rfind(':') + 1);
            store->entries_.clear();
            store->entries_.emplace(std::move(legacy), "legacy encoding");
        };
        EXPECT_EQ(co_await read_one(db), "old-id");
        install_legacy("v3:id:one:");
        EXPECT_EQ(co_await read_one(db), "new-id");
        store->entries_.clear();
        EXPECT_EQ(co_await read_sql_cached(db, "key"), "old-sql");
        install_legacy("v3:sql:");
        EXPECT_EQ(co_await read_sql_cached(db, "key"), "new-sql");
    });
}

TEST(Ruvia, db_query_result_cache_invalidation_owns_cold_ids_and_tags) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const bool use_span : {false, true}) {
        SCOPED_TRACE(use_span ? "span" : "variadic");
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
            {{.rows_ = {"warm"}}, {.rows_ = {"after-tag"}}, {.rows_ = {"after-remove"}}});
        run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
            const auto db = connected.executor();
            EXPECT_EQ(co_await read_one(db), "warm");
            auto prepare = [&](bool by_tag) {
                std::string name(by_tag ? "ReCoRdS" : cache_id);
                const auto cache = db.query_result_cache();
                const std::string_view views[]{"unrelated", name};
                if (use_span) {
                    return by_tag ? cache.invalidate_tags(std::span(views)) : cache.remove(std::span(views));
                }
                return by_tag ? cache.invalidate_tags(std::string("unrelated"), name) : cache.remove(std::string("unrelated"), name);
            };
            auto tags = prepare(true);
            auto ids = prepare(false);
            EXPECT_EQ(co_await read_one(db), "warm");
            co_await std::move(tags);
            EXPECT_EQ(co_await read_one(db), "after-tag");
            co_await std::move(ids);
            EXPECT_EQ(co_await read_one(db), "after-remove");
        });
    }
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

TEST(Ruvia, db_query_result_cache_invalidation_drains_pending_writes) {
    using peer_type = ruvia::test::backend_startup_peer;
    for (const bool clear : {false, true}) {
        SCOPED_TRACE(clear ? "clear" : "remove");
        peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"stale"}, .deferred_ = clear}, {.rows_ = {"fresh"}}});
        decltype(auto) io = ruvia::test::new_test_io_context();
        auto attachment = ruvia::event_loop_attachment(io);
        auto store = std::make_shared<query_cache_test::memory_query_cache_store>();
        ruvia::db_client database(attachment.loop(), database_peer.config(), store, ruvia::db_cache_config{});
        ruvia::test::drive_backend_client(attachment, database, [&](ruvia::db_client& connected) -> ruvia::task<void> {
            const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            ruvia::stop_source release_write;
            bool writing = false;
            auto hold_write = [&]() -> ruvia::task<void> {
                writing = true;
                (void)co_await ruvia::sleep_for(connected.worker(), std::chrono::seconds(5), release_write.token());
            };
            store->before_next_set_ = hold_write;
            bool invalidating = false;
            auto invalidate = [&]() -> ruvia::task<void> {
                invalidating = true;
                if (clear) {
                    co_await executor.query_result_cache().clear();
                } else {
                    co_await executor.query_result_cache().remove(cache_id);
                }
            };
            query_cache_test::read_outcome before;
            query_cache_test::read_outcome waiter;
            ruvia::stop_source stop_waiter;
            ruvia::task_group work(connected.worker());
            work.spawn(query_cache_test::read_many_into(executor, before));
            if (clear) {
                co_await query_cache_test::wait_until(connected.worker(), [&] {
                    return database_peer.postgres_parses().size() == 1;
                });
                const auto gets_before = store->get_count_;
                work.spawn(query_cache_test::read_many_into(executor.with_options({.stop_token_ = stop_waiter.token()}), waiter));
                co_await query_cache_test::wait_until(connected.worker(), [&] {
                    return store->get_count_ > gets_before;
                });
                database_peer.release_replies();
            }
            co_await query_cache_test::wait_until(connected.worker(), [&] {
                return writing;
            });
            work.spawn(invalidate());
            co_await query_cache_test::wait_until(connected.worker(), [&] {
                return invalidating;
            });
            if (clear) {
                stop_waiter.request_stop();
                co_await query_cache_test::wait_until(connected.worker(), [&] {
                    return waiter.done_;
                });
                EXPECT_EQ(waiter.error_, ruvia::backend_error_code::cancelled);
            }
            release_write.request_stop();
            co_await work.join();
            EXPECT_EQ(before.value_, "stale");
            EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({"fresh"}));
            EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({"fresh"}));
        });
    }
}

TEST(Ruvia, db_query_result_cache_discarded_invalidation_leaves_existing_fill_intact) {
    using peer_type = ruvia::test::backend_startup_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"first"}, .deferred_ = true}, {.rows_ = {"second"}}});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    auto store = std::make_shared<query_cache_test::memory_query_cache_store>();
    ruvia::db_client database(attachment.loop(), database_peer.config(), store, ruvia::db_cache_config{});
    ruvia::test::drive_backend_client(attachment, database, [&](ruvia::db_client& connected) -> ruvia::task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        query_cache_test::read_outcome before;
        ruvia::task_group work(connected.worker());
        work.spawn(query_cache_test::read_many_into(executor, before));
        co_await query_cache_test::wait_until(connected.worker(), [&] {
            return database_peer.postgres_parses().size() == 1;
        });
        (void)executor.query_result_cache().remove(cache_id);
        (void)executor.query_result_cache().clear();
        database_peer.release_replies();
        co_await work.join();
        EXPECT_EQ(before.value_, "first");
        EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({"first"}));
    });
}

TEST(Ruvia, db_query_result_cache_custom_store_hit_honors_cancellation) {
    using peer_type = ruvia::test::backend_startup_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.rows_ = {"first"}}});
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    auto store = std::make_shared<query_cache_test::memory_query_cache_store>();
    ruvia::db_client database(attachment.loop(), database_peer.config(), store, ruvia::db_cache_config{});
    ruvia::test::drive_backend_client(attachment, database, [&](ruvia::db_client& connected) -> ruvia::task<void> {
        const auto executor = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({"first"}));
        ruvia::stop_source stop;
        stop.request_stop();
        query_cache_test::read_outcome cancelled;
        co_await query_cache_test::read_many_into(executor.with_options({.stop_token_ = stop.token()}), cancelled);
        EXPECT_EQ(cancelled.error_, ruvia::backend_error_code::cancelled);
        try {
            co_await executor.with_options({.stop_token_ = stop.token()}).query_result_cache().remove(std::span<const std::string_view>{});
            ADD_FAILURE() << "an empty invalidation lost its cancellation";
        } catch (const ruvia::db_error& error) {
            EXPECT_EQ(error.code(), ruvia::backend_error_code::cancelled);
        }
        EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({"first"}));
    });
}

TEST(Ruvia, db_query_result_cache_committed_writes_ignore_caller_stop) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    enum class path { execute,
        raw,
        orm,
        batch,
        tx_raw,
        tx_orm,
        tx_batch };
    for (const auto route : {path::execute, path::raw, path::orm, path::batch, path::tx_raw, path::tx_orm, path::tx_batch}) {
        SCOPED_TRACE(static_cast<int>(route));
        const bool tx = route == path::tx_raw || route == path::tx_orm || route == path::tx_batch;
        std::vector<peer_type::postgres_reply> replies{{.rows_ = {"old"}}};
        if (tx) {
            replies.push_back({.column_ = "", .command_ = "BEGIN", .status_ = 'T'});
        }
        if (route == path::execute) {
            replies.push_back({.column_ = "", .command_ = "UPDATE 1"});
        } else {
            replies.push_back({.rows_ = {"new"}, .command_ = "INSERT 0 1", .status_ = tx ? 'T' : 'I'});
        }
        if (tx) {
            replies.push_back({.column_ = "", .command_ = "COMMIT"});
        }
        replies.push_back({.rows_ = {"new"}});
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        decltype(auto) io = test::new_test_io_context();
        event_loop_attachment attachment(io);
        auto store = std::make_shared<memory_query_cache_store>();
        db_client client(attachment.loop(), peer.config(), store, db_cache_config{});
        test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
            const auto db = connected.executor();
            EXPECT_EQ(co_await read_one(db), "old");
            stop_source stop;
            const auto writer = db.with_options({.stop_token_ = stop.token()});
            store->before_next_advance_ = [&](const operation_options& cleanup) {
                stop.request_stop();
                EXPECT_TRUE(cleanup.timeout_.has_value());
                if (cleanup.stop_token_.stop_requested()) {
                    throw db_error(backend_error_code::cancelled, db_driver::postgresql, "cache write cancelled");
                }
            };
            auto write = [&](auto& target) -> task<void> {
                constexpr std::string_view insert = "INSERT INTO records (v) VALUES ('new') RETURNING v";
                if (route == path::orm || route == path::tx_orm) {
                    record row;
                    row.set<"v">("new");
                    (void)co_await target.template repository<record>().insert_builder(row).returning().get_many();
                } else if (route == path::batch || route == path::tx_batch) {
                    auto batch = target.pipeline();
                    batch.query(insert);
                    (void)co_await batch.flush();
                } else if (route == path::execute) {
                    (void)co_await target.execute("UPDATE records SET v = 'new'");
                } else {
                    (void)co_await target.query(insert);
                }
            };
            if (tx) {
                co_await writer.in_transaction([&](db_transaction& transaction) -> task<void> {
                    co_await write(transaction);
                    EXPECT_EQ(co_await read_one(db), "old");
                });
            } else {
                co_await write(writer);
            }
            EXPECT_EQ(co_await read_one(db), "new");
        });
    }
}
#endif  // RUVIA_ENABLE_POSTGRESQL

#ifdef RUVIA_ENABLE_MARIADB
TEST(Ruvia, db_query_result_cache_mariadb_implicit_commit_survives_rollback) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    for (const bool batch : {false, true}) {
        for (const bool ddl_error : {false, true}) {
            SCOPED_TRACE(batch);
            SCOPED_TRACE(ddl_error);
            std::vector<peer_type::maria_reply> replies{
                {.rows_ = {"old"}},
                {.column_ = "", .status_ = 3},
                {.column_ = "", .affected_rows_ = 1, .status_ = 3, .batch_ = batch ? 2U : 1U},
            };
            if (ddl_error) {
                replies.push_back({.error_ = "DDL rejected after commit"});
            } else {
                replies.push_back({.column_ = ""});
            }
            replies.push_back({.column_ = ""});  // Explicit rollback, or failure retirement.
            replies.push_back({.rows_ = {"new"}});
            peer_type peer(std::move(replies), peer_type::after_startup::idle);
            auto config = peer.config(db_driver::mariadb);
            config.statement_policy_ = db_statement_policy::unnamed_one_shot;
            decltype(auto) io = test::new_test_io_context();
            event_loop_attachment attachment(io);
            auto store = std::make_shared<memory_query_cache_store>();
            db_client client(attachment.loop(), config, store, db_cache_config{});
            test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
                const auto db = connected.executor();
                EXPECT_EQ(co_await read_one(db), "old");
                co_await db.in_transaction([&](db_transaction& tx) -> task<void> {
                    constexpr std::string_view update = "UPDATE records SET v = 'new'";
                    constexpr std::string_view ddl = "ALTER TABLE other ADD COLUMN n INT";
                    store->before_next_advance_ = [&](const operation_options&) {
                        EXPECT_FALSE(tx.active());
                    };
                    try {
                        if (batch) {
                            auto commands = tx.pipeline();
                            commands.execute(update).execute(ddl);
                            (void)co_await commands.flush();
                        } else {
                            (void)co_await tx.execute(update);
                            (void)co_await tx.execute(ddl);
                        }
                        EXPECT_FALSE(ddl_error);
                    } catch (const db_error& error) {
                        EXPECT_TRUE(ddl_error);
                        EXPECT_EQ(error.code(), backend_error_code::command_failed);
                    }
                    if (tx.active()) {
                        co_await tx.rollback();
                    }
                });
                EXPECT_EQ(co_await read_one(db), "new");
            });
        }
    }
}

// Forward live backend sessions and optionally withhold an entire reply.
// When driven on the client's event loop, no reply can arrive in the same
// worker turn in which it sent the command.
class cache_backend_relay final {
public:
    cache_backend_relay(asio::io_context& io, ruvia::port_number backend_port) :
        listener_(io, {asio::ip::address_v4::loopback(), 0}),
        backend_(asio::ip::address_v4::loopback(), backend_port.value()) {
        asio::co_spawn(io, serve(), [this](std::exception_ptr) {
            close();
        });
    }

    [[nodiscard]] std::uint16_t port() const {
        return listener_.local_endpoint().port();
    }

    [[nodiscard]] std::size_t reply_chunks() const noexcept {
        return reply_chunks_;
    }

    void hold_next_reply(std::shared_ptr<ruvia::stop_source> stop = {}) {
        const std::scoped_lock lock(hold_mutex_);
        next_reply_hold_.emplace(std::move(stop));
    }

    void clear_reply_hold() {
        const std::scoped_lock lock(hold_mutex_);
        next_reply_hold_.reset();
    }

    [[nodiscard]] bool wait_for_held_reply(std::chrono::seconds timeout) {
        return held_reply_.try_acquire_for(timeout);
    }

    void close() noexcept {
        std::error_code ignored;
        listener_.close(ignored);
        for (const auto& session : sessions_) {
            session->close();
        }
    }

private:
    struct session final {
        explicit session(const asio::any_io_executor& executor) :
            client_(executor),
            database_(executor) {}

        void close() noexcept {
            std::error_code ignored;
            client_.close(ignored);
            database_.close(ignored);
        }

        asio::ip::tcp::socket client_;
        asio::ip::tcp::socket database_;
    };

    asio::awaitable<void> forward(asio::ip::tcp::socket& from, asio::ip::tcp::socket& to, bool reply) {
        std::array<char, 4096> buffer;
        bool holding_replies = false;
        for (;;) {
            const auto received = co_await from.async_read_some(asio::buffer(buffer), asio::use_awaitable);
            if (reply) {
                ++reply_chunks_;
                if (!holding_replies) {
                    auto stop = take_reply_hold();
                    if (stop) {
                        holding_replies = true;
                        if (*stop) {
                            (*stop)->request_stop();
                        }
                        held_reply_.release();
                    }
                }
                if (holding_replies) {
                    // Keep this connection open without delivering any more
                    // reply bytes until the host closes it.
                    continue;
                }
            }
            co_await asio::async_write(to, asio::buffer(buffer.data(), received), asio::use_awaitable);
        }
    }

    [[nodiscard]] std::optional<std::shared_ptr<ruvia::stop_source>> take_reply_hold() {
        const std::scoped_lock lock(hold_mutex_);
        return std::exchange(next_reply_hold_, std::nullopt);
    }

    asio::awaitable<void> proxy(std::shared_ptr<session> connection) {
        co_await connection->database_.async_connect(backend_, asio::use_awaitable);
        asio::co_spawn(listener_.get_executor(), forward(connection->client_, connection->database_, false), [connection](std::exception_ptr) {
            connection->close();
        });
        co_await forward(connection->database_, connection->client_, true);
    }

    asio::awaitable<void> serve() {
        for (;;) {
            auto connection = std::make_shared<session>(listener_.get_executor());
            co_await listener_.async_accept(connection->client_, asio::use_awaitable);
            sessions_.push_back(connection);
            asio::co_spawn(listener_.get_executor(), proxy(connection), [connection](std::exception_ptr) {
                connection->close();
            });
        }
    }

    asio::ip::tcp::acceptor listener_;
    std::vector<std::shared_ptr<session>> sessions_;
    asio::ip::tcp::endpoint backend_;
    std::size_t reply_chunks_{0};
    std::mutex hold_mutex_;
    std::optional<std::shared_ptr<ruvia::stop_source>> next_reply_hold_;
    std::binary_semaphore held_reply_{0};
};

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

TEST(Ruvia, db_query_result_cache_sql_lexer_and_write_table_invalidation_coverage) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;

#ifdef RUVIA_ENABLE_POSTGRESQL
    {
        const std::array<std::string_view, 5> pg_writes{
            "/* /* */ SELECT */ UPDATE records SET v = 'v1'",
            "SELECT '\\'; UPDATE records SET v = 'v2'",
            "ALTER TABLE ONLY other RENAME TO records",
            "DROP TABLE IF EXISTS other, records",
            "COPY records FROM STDIN",
        };
        std::vector<peer_type::postgres_reply> replies{{.rows_ = {"v0"}}};
        for (std::size_t i = 0; i < pg_writes.size(); ++i) {
            replies.push_back({.column_ = "", .command_ = "OK"});
            replies.push_back({.rows_ = {"v" + std::to_string(i + 1)}});
        }
        peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::move(replies));
        run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "v0");
            for (std::size_t i = 0; i < pg_writes.size(); ++i) {
                (void)co_await db.execute(pg_writes[i]);
                EXPECT_EQ(co_await read_one(db), "v" + std::to_string(i + 1)) << pg_writes[i];
            }
        });
    }
#endif

#ifdef RUVIA_ENABLE_MARIADB
    {
        const std::array<std::string_view, 6> maria_writes{
            "# leading comment\nUPDATE records SET v = 'm1'",
            "RENAME TABLE records TO records_archive",
            "UPDATE other, records SET records.v = 'm3'",
            "UPDATE other o JOIN records r ON o.id = r.id SET r.v = 'm4'",
            "DELETE r FROM other o JOIN records r ON o.id = r.id",
            "DELETE FROM other USING other JOIN records ON other.id = records.id",
        };
        std::vector<peer_type::maria_reply> replies{{.rows_ = {"m0"}}};
        for (std::size_t i = 0; i < maria_writes.size(); ++i) {
            replies.push_back({.column_ = "", .affected_rows_ = 1});
            replies.push_back({.rows_ = {"m" + std::to_string(i + 1)}});
        }
        peer_type peer(std::move(replies), peer_type::after_startup::idle);
        auto config = peer.config(db_driver::mariadb);
        config.statement_policy_ = db_statement_policy::unnamed_one_shot;
        run_cached_client(config, [&](db_client& connected) -> task<void> {
            const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
            EXPECT_EQ(co_await read_one(db), "m0");
            for (std::size_t i = 0; i < maria_writes.size(); ++i) {
                (void)co_await db.execute(maria_writes[i]);
                EXPECT_EQ(co_await read_one(db), "m" + std::to_string(i + 1)) << maria_writes[i];
            }
        });
    }
#endif
}

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_result_cache_timed_out_transaction_commit_invalidates_writes) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::reaccept,
        {
            {.rows_ = {"old"}},
            {.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
            {.column_ = "", .command_ = "UPDATE 1", .status_ = 'T'},
            {.column_ = "", .command_ = "COMMIT", .deferred_ = true, .ready_after_hold_ = true},
            {.rows_ = {"new"}},
        });
    run_cached_client(peer.config(), [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        EXPECT_EQ(co_await read_one(db), "old");
        try {
            co_await db.in_transaction([](db_transaction& tx) -> task<void> {
                (void)co_await tx.execute("UPDATE records SET v = 'new'");
                co_await tx.commit({.timeout_ = operation_timeout(std::chrono::steady_clock::now() + std::chrono::milliseconds(100))});
            });
            ADD_FAILURE() << "COMMIT completed without ReadyForQuery";
        } catch (const db_error& error) {
            EXPECT_EQ(error.code(), backend_error_code::timeout);
        }
        peer.release_replies();
        EXPECT_EQ(co_await read_one(db), "new");
    });
}

TEST(Ruvia, db_query_result_cache_explicit_invalidate_tags_reports_store_errors_despite_ignore_errors) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.rows_ = {"old"}}, {.column_ = "", .command_ = "UPDATE 1"}});
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    auto store = std::make_shared<memory_query_cache_store>();
    db_client client(attachment.loop(), peer.config(), store, db_cache_config{.ignore_errors_ = true});
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        EXPECT_EQ(co_await read_one(db), "old");

        // Explicit invalidate_tags() must report store failures even when ignore_errors_ is true.
        store->before_next_advance_ = [](const operation_options&) {
            throw std::runtime_error("cache store unavailable");
        };
        EXPECT_THROW(co_await db.query_result_cache().invalidate_tags("records"), std::runtime_error);

        // Automatic write invalidation still respects ignore_errors_ = true.
        store->before_next_advance_ = [](const operation_options&) {
            throw std::runtime_error("cache store unavailable");
        };
        (void)co_await db.execute("UPDATE records SET v = 'new'");
    });
}

TEST(Ruvia, db_query_result_cache_postgresql_raw_commit_inside_transaction_invalidates_writes_after_drop) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {
            {.rows_ = {"old"}},
            {.column_ = "", .command_ = "BEGIN", .status_ = 'T'},
            {.column_ = "", .command_ = "UPDATE 1", .status_ = 'T'},
            {.column_ = "", .command_ = "COMMIT", .status_ = 'I'},
            {.column_ = "", .command_ = "ROLLBACK", .status_ = 'I'},
            {.rows_ = {"new"}},
        });
    run_cached_client(peer.config(), [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        EXPECT_EQ(co_await read_one(db), "old");
        co_await db.in_transaction([](db_transaction& tx) -> task<void> {
            (void)co_await tx.execute("UPDATE records SET v = 'new'");
            (void)co_await tx.execute("COMMIT");
            // Subsequent rollback after raw SQL COMMIT must still invalidate
            // the durably committed writes.
            co_await tx.rollback();
        });
        EXPECT_EQ(co_await read_one(db), "new");
    });
}

#ifdef RUVIA_ENABLE_REDIS
TEST(Ruvia, db_client_with_redis_cache_executor_retires_cleanly_on_off_worker_drop_and_guards_affinity) {
    using namespace ruvia;
    redis_store_peer mock_redis;
    worker_pool loops({.loop_count_ = 1});
    loops.start();
    auto loop = loops.loop(0);

    const redis_config rcfg{.host_ = "127.0.0.1", .port_ = mock_redis.port(), .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    redis_client rclient(loop, rcfg);
    loop.submit([&]() -> task<void> {
        co_await rclient.connect();
    }())
        .take_value()
        .take_value();

    std::optional<redis_executor> off_worker_exec;
    std::unique_ptr<db_client> unstarted_db;
    db_config dcfg;
    dcfg.driver_ = db_driver::postgresql;
    dcfg.host_ = "127.0.0.1";
    dcfg.port_ = port_number(5432);
    dcfg.username_ = "test";
    dcfg.database_ = "test";

    loop.submit([&]() -> task<void> {
        auto exec = rclient.executor();
        off_worker_exec.emplace(exec);
        unstarted_db = std::make_unique<db_client>(loop, dcfg, exec, db_cache_config{});
        co_return;
    }())
        .take_value()
        .take_value();

    // Off-worker make_redis_query_cache_store throws std::logic_error instead of terminating.
    EXPECT_THROW((void)make_redis_query_cache_store(*off_worker_exec), std::logic_error);

    // Off-worker destruction of an unstarted db_client holding a worker-bound
    // redis_executor retires its state on the bound worker instead of terminating.
    unstarted_db.reset();

    loop.submit([&]() -> task<void> {
        off_worker_exec.reset();
        co_await rclient.shutdown();
    }())
        .take_value()
        .take_value();
    loops.request_stop();
    loops.join();
}
#endif
#endif  // RUVIA_ENABLE_POSTGRESQL

TEST(Ruvia, db_transaction_explicitly_rejects_cached_queries_and_repository_options) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {{.column_ = "", .command_ = "BEGIN", .status_ = 'T'}, {.column_ = "", .command_ = "COMMIT"}});
    auto config = peer.config();
#else
    peer_type peer(std::vector<peer_type::maria_reply>({{.column_ = "", .status_ = 3}, {.column_ = "", .status_ = 2}}),
        peer_type::after_startup::idle);
    const auto config = peer.config(db_driver::mariadb);
#endif
    run_cached_client(config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});
        db_query pooled_cached;
        pooled_cached.select(db_expr::column("v")).from("records").cache({.id_ = "pipe-rejected"});
        EXPECT_THROW((void)db.pipeline().query(pooled_cached), std::logic_error);

        co_await db.in_transaction([](db_transaction& tx) -> task<void> {
            db_query cached_q;
            cached_q.select(db_expr::column("v")).from("records").cache({.id_ = "tx-rejected"});
            EXPECT_THROW((void)tx.query(cached_q), std::logic_error);
            EXPECT_THROW((void)tx.with_options({.timeout_ = std::chrono::seconds(1)}).query(cached_q), std::logic_error);
            EXPECT_THROW((void)tx.pipeline().query(cached_q), std::logic_error);

            auto repo = tx.repository<record>();
            EXPECT_THROW((void)repo.find({.cache_ = db_cache_options{.id_ = "tx-repo"}}), std::logic_error);
            EXPECT_THROW((void)repo.find_first({.cache_ = db_cache_options{.id_ = "tx-repo-first"}}), std::logic_error);
            EXPECT_THROW((void)repo.find_and_count({.cache_ = db_cache_options{.id_ = "tx-repo-count"}}), std::logic_error);

            auto builder = repo.query_builder();
            builder.cache({.id_ = "tx-builder"});
            EXPECT_THROW((void)builder.get_many(), std::logic_error);
            EXPECT_THROW((void)builder.get_count(), std::logic_error);
            co_await tx.commit();
        });
    });
}

TEST(Ruvia, db_query_result_cache_handles_utf8_identifiers_doubled_quotes_and_pg_unicode_identifiers) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle,
        {
            {.rows_ = {"u_old"}},
            {.column_ = "", .command_ = "UPDATE 1"},
            {.rows_ = {"u_new"}},
            {.rows_ = {"pg_old"}},
            {.column_ = "", .command_ = "UPDATE 1"},
            {.rows_ = {"pg_new"}},
            {.rows_ = {"q_old"}},
            {.rows_ = {"q_after_invalidate"}},
        });
    auto config = peer.config();
#else
    peer_type peer(std::vector<peer_type::maria_reply>({
                       {.rows_ = {"u_old"}},
                       {.column_ = "", .affected_rows_ = 1},
                       {.rows_ = {"u_new"}},
                       {.rows_ = {"pg_old"}},
                       {.column_ = "", .affected_rows_ = 1},
                       {.rows_ = {"pg_new"}},
                       {.rows_ = {"q_old"}},
                       {.rows_ = {"q_after_invalidate"}},
                   }),
        peer_type::after_startup::idle);
    const auto config = peer.config(db_driver::mariadb);
#endif
    run_cached_client(config, [](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});

        const auto read_cell = [&db](const db_query& q) -> task<std::string> {
            const auto rows = co_await db.query(q);
            co_return rows[0][0].as<std::string>().value();
        };

        // 1. Unquoted UTF-8 table name in SELECT invalidated by quoted UTF-8 UPDATE.
        db_query utf8_q;
        utf8_q.select(db_expr::raw_sql("(SELECT v FROM 用户 LIMIT 1)")).cache({.id_ = "utf8-tbl"});
        EXPECT_EQ(co_await read_cell(utf8_q), "u_old");
        EXPECT_EQ(co_await read_cell(utf8_q), "u_old");
        (void)co_await db.execute("UPDATE \"用户\" SET v = 'u_new'");
        EXPECT_EQ(co_await read_cell(utf8_q), "u_new");

        // 2. PostgreSQL Unicode identifier UPDATE U&"\0072ecords" invalidates cached "records".
        EXPECT_EQ(co_await read_one(db), "pg_old");
        EXPECT_EQ(co_await read_one(db), "pg_old");
        (void)co_await db.execute(R"(UPDATE U&"\0072ecords" SET v = 'pg_new')");
        EXPECT_EQ(co_await read_one(db), "pg_new");

        // 3. Doubled quote in quoted identifier ("my""tbl") normalizes to "my\"tbl".
        db_query quoted_q;
        quoted_q.select(db_expr::column("v")).from("my\"tbl").cache({.id_ = "doubled-quote"});
        EXPECT_EQ(co_await read_cell(quoted_q), "q_old");
        EXPECT_EQ(co_await read_cell(quoted_q), "q_old");
        co_await db.query_result_cache().invalidate_tags("my\"tbl");
        EXPECT_EQ(co_await read_cell(quoted_q), "q_after_invalidate");
    });
}

#if defined(RUVIA_ENABLE_POSTGRESQL) && defined(RUVIA_ENABLE_REDIS)
TEST(Ruvia, db_query_result_cache_remove_rejects_another_clients_cold_id_fill) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    redis_store_peer redis_peer;
    peer_type peer(std::vector<std::vector<peer_type::postgres_reply>>{
        {{.rows_ = {"stale"}, .deferred_ = true}, {.rows_ = {"fresh"}}, {.rows_ = {"fresh-one"}}}, {}
    });
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    redis_client redis(attachment.loop(), {.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = client_tls_mode::disabled}, .pool_size_per_worker_ = 1});
    test::drive_backend_client(attachment, redis, [&](redis_client& connected) -> task<void> {
        db_client reader(attachment.loop(), peer.config(), connected.executor(), db_cache_config{});
        db_client remover(attachment.loop(), peer.config(), connected.executor(), db_cache_config{});
        auto exercise_reader = [&](db_client&) -> task<void> {
            auto exercise_remover = [&](db_client&) -> task<void> {
                read_outcome before;
                const auto db = reader.executor().with_options({.timeout_ = std::chrono::seconds(5)});
                task_group reads(reader.worker());
                reads.spawn(read_many_into(db, before));
                co_await wait_until(reader.worker(), [&] {
                    return !peer.postgres_parses().empty();
                });
                // remover runs on a separate db_client with no local fill table
                // entry for reader's miss; only the monotonic id generation fence
                // prevents reader's stale cold fill from resurrecting cache_id.
                co_await remover.executor().query_result_cache().remove(cache_id);
                peer.release_replies();
                co_await reads.join();
                EXPECT_FALSE(before.error_.has_value());
                EXPECT_EQ(before.value_, "stale");
                EXPECT_EQ(co_await read_many(db), std::vector<std::string>({"fresh"}));
                EXPECT_EQ(co_await read_many(db), std::vector<std::string>({"fresh"}));
                EXPECT_EQ(co_await read_one(db), "fresh-one");
                EXPECT_EQ(co_await read_one(db), "fresh-one");
            };
            co_await test::exercise_backend_client(remover, exercise_remover);
        };
        co_await test::exercise_backend_client(reader, exercise_reader);
    });
}
#endif

#ifdef RUVIA_ENABLE_POSTGRESQL
TEST(Ruvia, db_query_result_cache_dependency_indexed_fills_and_binary_decimal_roundtrip) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
    constexpr std::uint32_t pg_numeric_oid = 1700;
    peer_type peer(
        peer_type::protocol::postgresql,
        false,
        peer_type::after_startup::idle,
        std::vector<peer_type::postgres_reply>{
            {.rows_ = {"keep-records"}, .deferred_ = true},
            {.rows_ = {"drop-other"}, .deferred_ = true},
            {.rows_ = {"fresh-other"}},
            {.column_ = "amount", .type_ = pg_numeric_oid, .rows_ = {"-12345678901234567890.12345678", "0.0000", "42"}},
        },
        2);
    auto cfg = peer.config();
    cfg.pool_size_per_worker_ = 2;
    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    auto store = std::make_shared<memory_query_cache_store>();
    db_client client(attachment.loop(), cfg, store, db_cache_config{});
    test::drive_backend_client(attachment, client, [&](db_client& connected) -> task<void> {
        const auto db = connected.executor().with_options({.timeout_ = std::chrono::seconds(5)});

        db_query other_q;
        other_q.select(db_expr::column("v")).from("other_records").cache({.duration_ = cache_lifetime});

        read_outcome records_leader;
        read_outcome records_follower;
        read_outcome other_leader;

        auto read_other_into = [&](read_outcome& out) -> task<void> {
            try {
                const auto rows = co_await db.query(other_q);
                out.value_ = rows.front()[0].as<std::string>().value();
            } catch (const db_error& error) {
                out.error_ = error.code();
            }
            out.done_ = true;
        };

        task_group scope(connected.worker());
        scope.spawn(read_many_into(db, records_leader));
        scope.spawn(read_many_into(db, records_follower));
        co_await wait_until(connected.worker(), [&] {
            return peer.postgres_parses().size() == 1U && store->get_count_ >= 1U;
        });
        scope.spawn(read_other_into(other_leader));
        co_await wait_until(connected.worker(), [&] {
            return peer.postgres_parses().size() == 2U && store->get_count_ >= 2U;
        });

        // Invalidating "other_records" must NOT invalidate the unrelated in-flight
        // "records" fill or break its in-memory follower sharing.
        co_await db.query_result_cache().invalidate_tags("other_records");
        peer.release_replies();
        co_await scope.join();

        EXPECT_FALSE(records_leader.error_.has_value());
        EXPECT_EQ(records_leader.value_, "keep-records");
        EXPECT_FALSE(records_follower.error_.has_value());
        EXPECT_EQ(records_follower.value_, "keep-records");
        EXPECT_FALSE(other_leader.error_.has_value());
        EXPECT_EQ(other_leader.value_, "drop-other");

        // "records" was stored by its uninvalidated fill; "other_records" was fenced and refetches.
        EXPECT_EQ(co_await read_many(db), std::vector<std::string>({"keep-records"}));
        const auto refreshed_other = co_await db.query(other_q);
        EXPECT_EQ(refreshed_other.front()[0].as<std::string>().value(), "fresh-other");

        // Binary decimal round-trip across 128-bit high-limb negative, fractional zero, and integer decimals.
        db_query dec_q;
        dec_q.select(db_expr::column("amount")).from("ledger").cache({.id_ = "ledger-decimals", .duration_ = cache_lifetime});
        const auto check_decimals = [](const db_rows& rows) {
            ASSERT_EQ(rows.size(), 3U);
            EXPECT_EQ(rows[0][0].type(), db_value_type::decimal);
            EXPECT_EQ(rows[0][0].as<decimal>().value(), decimal("-12345678901234567890.12345678"));
            EXPECT_EQ(rows[0][0].as<std::string>().value(), "-12345678901234567890.12345678");
            EXPECT_EQ(rows[1][0].as<decimal>().value(), decimal("0.0000"));
            EXPECT_EQ(rows[1][0].as<std::string>().value(), "0.0000");
            EXPECT_EQ(rows[2][0].as<decimal>().value(), decimal("42"));
            EXPECT_EQ(rows[2][0].as<std::string>().value(), "42");
        };
        check_decimals(co_await db.query(dec_q));
        check_decimals(co_await db.query(dec_q));
    });
}
#endif

class borrowed_fallback_controller final {
public:
    RUVIA_CONTROLLER_GROUP("/borrowed-fallback")
    RUVIA_ROUTES_BEGIN(borrowed_fallback_controller)
    RUVIA_GET("/borrowed", query_borrowed);
    RUVIA_GET("/default", query_default);
    RUVIA_GET("/analytics", query_analytics);
    RUVIA_GET("/missing", query_missing);
    RUVIA_ROUTES_END

private:
    ruvia::task<ruvia::http_response> query_borrowed(ruvia::context& c) {
        const auto rows = co_await ruvia::db(c, "borrowed").query("SELECT v FROM records");
        co_return c.text(rows.front()[0].as<std::string>().value());
    }

    ruvia::task<ruvia::http_response> query_default(ruvia::context& c) {
        const auto rows = co_await ruvia::db(c).query("SELECT v FROM records");
        co_return c.text(rows.front()[0].as<std::string>().value());
    }

    ruvia::task<ruvia::http_response> query_analytics(ruvia::context& c) {
        const auto rows = co_await ruvia::db(c, "analytics").query("SELECT v FROM records");
        co_return c.text(rows.front()[0].as<std::string>().value());
    }

    ruvia::task<ruvia::http_response> query_missing(ruvia::context& c) {
        try {
            (void)ruvia::db(c, "missing");
            co_return c.text("unexpected");
        } catch (const ruvia::db_error& error) {
            co_return c.text(error.code() == ruvia::backend_error_code::not_configured ? "not_configured" : "wrong_error");
        }
    }
};

TEST(Ruvia, borrowed_client_overlay_falls_back_to_host_db_capability) {
    using namespace ruvia;
    using peer_type = test::backend_startup_peer;
#ifdef RUVIA_ENABLE_POSTGRESQL
    peer_type host_default_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "v", .rows_ = {"host-default"}}});
    peer_type host_named_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "v", .rows_ = {"host-named"}}});
    peer_type borrowed_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, {{.column_ = "v", .rows_ = {"borrowed-custom"}}});
    auto host_default_cfg = host_default_peer.config();
    auto host_named_cfg = host_named_peer.config();
    auto borrowed_cfg = borrowed_peer.config();
#else
    peer_type host_default_peer(std::vector<peer_type::maria_reply>({{.column_ = "v", .rows_ = {"host-default"}}}), peer_type::after_startup::idle);
    peer_type host_named_peer(std::vector<peer_type::maria_reply>({{.column_ = "v", .rows_ = {"host-named"}}}), peer_type::after_startup::idle);
    peer_type borrowed_peer(std::vector<peer_type::maria_reply>({{.column_ = "v", .rows_ = {"borrowed-custom"}}}), peer_type::after_startup::idle);
    auto host_default_cfg = host_default_peer.config();
    host_default_cfg.driver_ = db_driver::mariadb;
    host_default_cfg.username_ = "test";
    auto host_named_cfg = host_named_peer.config();
    host_named_cfg.driver_ = db_driver::mariadb;
    host_named_cfg.username_ = "test";
    auto borrowed_cfg = borrowed_peer.config();
    borrowed_cfg.driver_ = db_driver::mariadb;
    borrowed_cfg.username_ = "test";
#endif

    worker_pool pool({.loop_count_ = 1});
    auto loop = pool.loop(0);
    db_client borrowed_client(loop, borrowed_cfg);
    pool.start();
    loop.submit(borrowed_client.connect()).take_value().take_value();
    {
        test_app app(loop);
        app.install(use_db(host_default_cfg))
            .install(use_db(db_registration_config{.alias_ = "analytics", .config_ = host_named_cfg}))
            .install(bind_db("borrowed", borrowed_client))
            .controllers<borrowed_fallback_controller>();

        const auto borrowed_resp = app.dispatch(test_request::get("/borrowed-fallback/borrowed"));
        const auto default_resp = app.dispatch(test_request::get("/borrowed-fallback/default"));
        const auto analytics_resp = app.dispatch(test_request::get("/borrowed-fallback/analytics"));
        const auto missing_resp = app.dispatch(test_request::get("/borrowed-fallback/missing"));
        EXPECT_EQ(borrowed_resp.body(), "borrowed-custom");
        EXPECT_EQ(default_resp.body(), "host-default");
        EXPECT_EQ(analytics_resp.body(), "host-named");
        EXPECT_EQ(missing_resp.body(), "not_configured");
    }
    loop.submit(borrowed_client.shutdown()).take_value().take_value();
    pool.join();
}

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
