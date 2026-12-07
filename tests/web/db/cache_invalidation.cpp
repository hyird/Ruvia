#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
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

#include "backend_client_fixture.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_repository.h"
#include "ruvia/event_loop.h"
#include "ruvia/move_only_function.h"
#include "ruvia/redis_orm.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "worker_task_fixture.h"

// Removing a query-result cache id must drop every result a repository builder
// cached under that id, so the next get_first/get_exists/get_count reads the
// database again.

namespace query_cache_test {

RUVIA_DB_ENTITY(record, "records", ruvia::db_column<"v", std::string>)

constexpr std::string_view cache_id = "item";
constexpr std::chrono::milliseconds cache_lifetime = std::chrono::minutes(1);
// What every cache entry starts with, as the framework writes it.
constexpr std::string_view cache_entry_magic = "RUVIAQC";

// A RESP2 key-value store answering GET, SET, DEL and SCAN on every accepted
// connection. Without credentials or a database index the client sends no
// handshake. All connections run on one thread, so the map needs no lock.
class redis_store_peer final {
public:
    redis_store_peer() :
        acceptor_(io_, {asio::ip::address_v4::loopback(), 0}),
        work_(asio::make_work_guard(io_)),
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
    ruvia::move_only_function<void()> on_read_;
    std::exception_ptr failure_;
    bool closing_{false};
    std::thread thread_;
};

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

// Runs `scenario` with a connected Redis client and a database client that
// caches through it, on one event loop; both shut down before a failure is
// reported.
template <typename scenario_type>
void run_with_query_cache(redis_store_peer& redis_peer, const ruvia::db_config& database_config, scenario_type& scenario, std::optional<std::size_t> max_reply_bytes = ruvia::redis_config{}.max_reply_bytes_) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    redis_config.max_reply_bytes_ = max_reply_bytes;
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            auto store = redis.redis();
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
            auto store = redis.redis();
            ruvia::db_client database(attachment.loop(), database_peer.config(), store, ruvia::db_cache_config{});
            try {
                co_await database.connect();
                const auto executor = database.db();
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
                    EXPECT_TRUE(moved_rows[index].find("v").value_->value() == many[index]);
                }
                // A user id that spells another id plus a shape name is its own
                // entry: it reads the database instead of the "one" result.
                constexpr std::string_view suffixed_id = "item-one";
                const std::vector<std::string> gamma({std::string("gamma")});
                EXPECT_TRUE(co_await read_many(executor, suffixed_id) == gamma);
                // Removing the caller's id drops every result shape cached under
                // it and leaves the independent id's entry alone.
                co_await executor.query_result_cache().remove(cache_id);
                EXPECT_EQ(redis_peer.key_count(), std::size_t{1});
                EXPECT_EQ(co_await read_one(executor), std::string("beta"));
                EXPECT_TRUE(!(co_await read_exists(executor)));
                EXPECT_EQ(co_await read_count(executor), std::uint64_t{5});
                EXPECT_TRUE(co_await read_many(executor, suffixed_id) == gamma);
                // A multi-id removal drops every shape for each id.
                co_await executor.query_result_cache().remove(cache_id, suffixed_id);
                EXPECT_EQ(redis_peer.key_count(), std::size_t{0});
                EXPECT_TRUE(co_await read_many(executor, suffixed_id) == std::vector<std::string>({std::string("delta")}));
                // Clear uses the same cached namespace prefix without touching
                // an unrelated Redis key.
                (void)co_await store.set("outside-cache", "keep");
                co_await executor.query_result_cache().clear();
                EXPECT_EQ(redis_peer.key_count(), std::size_t{1});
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
            ruvia::db_client database(attachment.loop(), database_peer.config(), redis.redis(), ruvia::db_cache_config{});
            try {
                co_await database.connect();
                const auto executor = database.db();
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

TEST(Ruvia, db_query_result_cache_preserves_empty_and_zero_column_results) {
    redis_store_peer redis_peer;
    // The entry magic, then little-endian 64-bit row and column counts.
    std::string empty(cache_entry_magic);
    const auto row_count_offset = cache_entry_magic.size();
    const auto column_count_offset = row_count_offset + 8;
    empty.append(16, '\0');
    redis_peer.poison_reads(empty);
    ruvia::test::backend_startup_peer database_peer(ruvia::test::backend_startup_peer::protocol::postgresql, false, ruvia::test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>());
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            ruvia::db_client database(attachment.loop(), database_peer.config(), redis.redis(), ruvia::db_cache_config{});
            try {
                co_await database.connect();
                auto query = database.db().repository<record>().query_builder();
                query.cache({.id_ = cache_id, .duration_ = cache_lifetime});
                auto empty_rows = co_await query.get_raw_many();
                EXPECT_TRUE(empty_rows.empty());
                auto empty_with_schema = decltype(empty)(empty);
                empty_with_schema[column_count_offset] = 1;
                empty_with_schema.push_back('\1');
                empty_with_schema.append(7, '\0');
                empty_with_schema.push_back('v');
                redis_peer.poison_reads(std::move(empty_with_schema));
                auto named_empty_rows = co_await query.get_raw_many();
                EXPECT_TRUE(named_empty_rows.empty());
                auto zero_columns = decltype(empty)(empty);
                zero_columns[row_count_offset] = 2;
                zero_columns.append(2, '\2');
                redis_peer.poison_reads(std::move(zero_columns));
                auto rows = co_await query.get_raw_many();
                EXPECT_EQ(rows.size(), 2u);
                EXPECT_TRUE(rows[0].empty());
                EXPECT_TRUE(rows[1].empty());
                for (const bool many : {false, true}) {
                    try {
                        if (many) {
                            (void)co_await query.get_scalars<std::string>();
                        } else {
                            (void)co_await query.get_scalar<std::string>();
                        }
                        ADD_FAILURE() << "scalar mapping accepted a row without a first column";
                    } catch (const ruvia::conversion_error& error) {
                        EXPECT_EQ(error.code(), ruvia::conversion_error::code_type::missing_column);
                    }
                }
                EXPECT_TRUE(empty_rows.empty());
                EXPECT_TRUE(named_empty_rows.empty());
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

// A corrupt entry claiming an enormous count of zero-column rows is an invalid
// cache entry: it is rejected before any row storage is reserved, so a cache
// that ignores errors reads the database instead.
TEST(Ruvia, db_query_result_cache_rejects_corrupt_zero_column_entries) {
    redis_store_peer redis_peer;
    std::string corrupt(cache_entry_magic);
    corrupt.append(8, '\xff');
    corrupt.append(8, '\0');
    redis_peer.poison_reads(std::move(corrupt));
    ruvia::test::backend_startup_peer database_peer(ruvia::test::backend_startup_peer::protocol::postgresql, false, ruvia::test::backend_startup_peer::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("fresh")})}}));
    decltype(auto) io = ruvia::test::new_test_io_context();
    auto attachment = ruvia::event_loop_attachment(io);
    const ruvia::redis_config redis_config{.host_ = "127.0.0.1", .port_ = redis_peer.port(), .tls_ = {.mode_ = ruvia::client_tls_mode::disabled}, .pool_size_per_worker_ = 1};
    auto exercise = [&]() -> ruvia::task<void> {
        ruvia::redis_client redis(attachment.loop(), redis_config);
        std::exception_ptr failure;
        try {
            co_await redis.connect();
            const auto store = redis.redis();
            ruvia::db_client database(attachment.loop(), database_peer.config(), store, ruvia::db_cache_config{.ignore_errors_ = true});
            try {
                co_await database.connect();
                const std::vector<std::string> fresh({std::string("fresh")});
                EXPECT_TRUE(co_await read_many(database.db()) == fresh);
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
            ruvia::db_client database(attachment.loop(), database_peer.config(), redis.redis(), ruvia::db_cache_config{});
            try {
                co_await database.connect();
                redis_peer.stall_next_read([&database] {
                    database.request_stop();
                });
                bool cancelled = false;
                try {
                    (void)co_await read_sql_cached(database.db(), "cancel-cache");
                } catch (const ruvia::redis_error& error) {
                    cancelled = error.code() == ruvia::backend_error_code::cancelled || error.code() == ruvia::backend_error_code::closing;
                }
                EXPECT_TRUE(cancelled);
            } catch (...) {
                failure = std::current_exception();
            }
            co_await database.shutdown();
            EXPECT_TRUE(!(co_await redis.redis().get("still-open")));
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
        const auto executor = database.db().with_options({.timeout_ = std::chrono::seconds(5)});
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
        const auto executor = database.db();
        auto query = executor.repository<record>().query_builder();
        query.cache({.id_ = cache_id, .duration_ = cache_lifetime});
        const auto first = co_await query.get_raw_many();
        EXPECT_EQ(first.size(), std::size_t{3});

        redis_peer.advance_time(cache_lifetime / 2);
        const auto hit = co_await query.get_raw_many();
        EXPECT_EQ(hit.size(), std::size_t{3});
        if (hit.size() == 3) {
            EXPECT_EQ(hit[0].find("v").value_->value(), original);
            EXPECT_TRUE(hit[1].find("v").value_->is_null());
            EXPECT_EQ(hit[2].find("v").value_->value(), "");
        }

        redis_peer.advance_time(cache_lifetime / 2);
        const auto fresh = co_await query.get_raw_many();
        EXPECT_EQ(fresh.size(), std::size_t{1});
        if (fresh.size() == 1) {
            EXPECT_EQ(fresh[0].find("v").value_->value(), "fresh");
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
        co_await store->set("tenant?:item", "matching", cache_lifetime, {});
        co_await store->set("tenantA:item", "untouched", cache_lifetime, {});
        co_await store->clear_prefix("tenant?:", {});
        EXPECT_FALSE((co_await store->get("tenant?:item", {})).has_value());
        EXPECT_EQ(co_await store->get("tenantA:item", {}), "untouched");
    };
    query_cache_test::run_with_query_cache(redis_peer, database_peer.config(), scenario);
}

// Concurrent misses of one key on one worker run the statement once: the
// first reader queries the database and the others take its result.
TEST(Ruvia, db_query_result_cache_coalesces_concurrent_misses_of_one_key) {
    using peer_type = ruvia::test::backend_startup_peer;
    redis_store_peer redis_peer;
    peer_type database_peer(peer_type::protocol::postgresql, false, peer_type::after_startup::idle, std::vector<ruvia::test::backend_startup_peer::postgres_reply>({{.rows_ = std::vector<std::string>({std::string("first")}), .deferred_ = true}}));
    std::array<query_cache_test::read_outcome, 3> outcomes;
    auto scenario = [&](ruvia::db_client& database, ruvia::redis_executor& store) -> ruvia::task<void> {
        const auto executor = database.db().with_options({.timeout_ = std::chrono::seconds(5)});
        ruvia::task_scope readers(database.worker());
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
        const auto executor = database.db().with_options({.timeout_ = std::chrono::seconds(5)});
        ruvia::stop_source stop;
        ruvia::task_scope readers(database.worker());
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
        const auto executor = database.db().with_options({.timeout_ = std::chrono::seconds(5)});
        ruvia::task_scope readers(database.worker());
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
        const auto executor = database.db().with_options({.timeout_ = std::chrono::seconds(5)});
        ruvia::task_scope readers(database.worker());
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

class memory_query_cache_store final : public ruvia::db_query_cache_store {
public:
    explicit memory_query_cache_store(std::optional<std::size_t> max_entry_bytes = std::nullopt) noexcept :
        max_entry_bytes_(max_entry_bytes) {}

    ruvia::task<std::optional<std::string>> get(std::string key, ruvia::operation_options) override {
        ++get_count_;
        const auto it = entries_.find(key);
        if (it == entries_.end()) {
            co_return std::nullopt;
        }
        co_return it->second;
    }

    ruvia::task<void> set(std::string key, std::string value, std::chrono::milliseconds ttl, ruvia::operation_options) override {
        ++set_count_;
        if (ttl.count() <= 0) {
            throw std::invalid_argument("cache ttl must be positive");
        }
        if (before_next_set_) {
            auto before_set = std::exchange(before_next_set_, {});
            co_await before_set();
        }
        entries_[std::move(key)] = std::move(value);
        co_return;
    }

    ruvia::task<void> remove(std::vector<std::string> keys, ruvia::operation_options) override {
        ++remove_count_;
        for (const auto& key : keys) {
            entries_.erase(key);
        }
        co_return;
    }

    ruvia::task<void> clear_prefix(std::string prefix, ruvia::operation_options) override {
        ++clear_count_;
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

    void set_max_entry_bytes(std::optional<std::size_t> limit) noexcept {
        max_entry_bytes_ = limit;
    }

    ruvia::move_only_function<ruvia::task<void>()> before_next_set_;
    std::map<std::string, std::string> entries_{};
    std::optional<std::size_t> max_entry_bytes_{};
    std::size_t get_count_{0};
    std::size_t set_count_{0};
    std::size_t remove_count_{0};
    std::size_t clear_count_{0};
};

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
        const auto executor = connected.db().with_options({.timeout_ = std::chrono::seconds(5)});
        const std::vector<std::string> first_rows({std::string("first"), std::string("second")});
        EXPECT_EQ(co_await read_many(executor), first_rows);
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{1});
        EXPECT_EQ(store->set_count_, std::size_t{1});

        // Second read is served from the custom store without touching the database.
        EXPECT_EQ(co_await read_many(executor), first_rows);
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{1});

        // remove() invalidates the id in the custom store.
        co_await executor.query_result_cache().remove(cache_id);
        EXPECT_EQ(store->remove_count_, std::size_t{1});
        EXPECT_TRUE(store->entries_.empty());
        EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({std::string("after-remove")}));
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{2});

        // clear() invokes clear_prefix() on the custom store.
        // The third execution of read_many reuses the prepared statement cached on its second run.
        co_await executor.query_result_cache().clear();
        EXPECT_EQ(store->clear_count_, std::size_t{1});
        EXPECT_TRUE(store->entries_.empty());
        EXPECT_EQ(co_await read_many(executor), std::vector<std::string>({std::string("after-clear")}));
        EXPECT_EQ(database_peer.postgres_parses().size(), std::size_t{2});

        // Concurrent misses still share a database result when the store cannot retain it.
        store->set_max_entry_bytes(std::size_t{0});
        const auto sets_before_coalescing = store->set_count_;
        const auto gets_before = store->get_count_;
        std::array<query_cache_test::read_outcome, 3> outcomes;
        ruvia::task_scope readers(connected.worker());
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
    });
}

TEST(Ruvia, db_query_result_cache_mixed_rows_honor_the_exact_store_limit) {
    using namespace ruvia;
    const auto* port_text = std::getenv("RUVIA_PG_PREPARED_PORT");
    if (port_text == nullptr) {
        GTEST_SKIP() << "Set RUVIA_PG_PREPARED_PORT to an isolated PostgreSQL instance (database, user and password: ruvia)";
    }
    const std::string_view port_string(port_text);
    std::uint16_t port = 0;
    const auto [end, error] = std::from_chars(port_string.data(), port_string.data() + port_string.size(), port);
    ASSERT_EQ(error, std::errc{});
    ASSERT_EQ(end, port_string.data() + port_string.size());
    ASSERT_NE(port, 0);

    decltype(auto) io = test::new_test_io_context();
    event_loop_attachment attachment(io);
    const auto store = std::make_shared<memory_query_cache_store>();
    db_client database(attachment.loop(), {.driver_ = db_driver::postgresql, .host_ = "127.0.0.1", .port_ = port_number(port), .username_ = "ruvia", .password_ = "ruvia", .tls_ = {.mode_ = client_tls_mode::disabled}, .database_ = "ruvia", .pool_size_per_worker_ = 1}, store, db_cache_config{});
    test::drive_backend_client(attachment, database, [&](db_client& connected) -> task<void> {
        const auto db = connected.db().with_options({.timeout_ = std::chrono::seconds(5)});
        (void)co_await db.execute("CREATE TEMP TABLE cached_mixed AS SELECT decode('00ff', 'hex') AS payload, ''::text AS blank, 'warm'::text AS label, NULL::text AS missing");
        db_query query;
        query.select(db_selection::star()).from("cached_mixed").cache({.duration_ = cache_lifetime});
        const auto check_row = [](const db_rows& rows, std::string_view expected) {
            ASSERT_EQ(rows.size(), 1U);
            ASSERT_EQ(rows[0].size(), 4U);
            const auto payload = rows[0][0].bytes();
            ASSERT_TRUE(payload.has_value());
            EXPECT_EQ(as_chars(*payload), std::string_view("\x00\xff", 2));
            EXPECT_EQ(rows[0][1].value(), "");
            EXPECT_EQ(rows[0][2].value(), expected);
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
        (void)co_await db.execute("UPDATE cached_mixed SET label = 'fits'");
        check_row(co_await db.query(query), "fits");
        (void)co_await db.execute("UPDATE cached_mixed SET label = 'miss'");
        const auto retained = co_await db.query(query);
        check_row(retained, "fits");

        co_await db.query_result_cache().clear();
        store->set_max_entry_bytes(entry_size - 1);
        check_row(co_await db.query(query), "miss");
        (void)co_await db.execute("UPDATE cached_mixed SET label = 'live'");
        check_row(co_await db.query(query), "live");
        check_row(retained, "fits");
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
            const auto executor = connected.db().with_options({.timeout_ = std::chrono::seconds(5)});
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
            ruvia::task_scope work(connected.worker());
            work.spawn(query_cache_test::read_many_into(executor, before));
            if (clear) {
                co_await query_cache_test::wait_until(connected.worker(), [&] {
                    return database_peer.postgres_parses().size() == 1;
                });
                const auto gets_before = store->get_count_;
                work.spawn(query_cache_test::read_many_into(executor, waiter));
                co_await query_cache_test::wait_until(connected.worker(), [&] {
                    return store->get_count_ > gets_before;
                });
                database_peer.release_replies();
                // This reader already joined the database fill; its result
                // is available even though the shared store has not written it.
                co_await query_cache_test::wait_until(connected.worker(), [&] {
                    return waiter.done_;
                });
                EXPECT_EQ(waiter.value_, "stale");
            }
            co_await query_cache_test::wait_until(connected.worker(), [&] {
                return writing;
            });
            work.spawn(invalidate());
            co_await query_cache_test::wait_until(connected.worker(), [&] {
                return invalidating;
            });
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
        const auto executor = connected.db().with_options({.timeout_ = std::chrono::seconds(5)});
        query_cache_test::read_outcome before;
        ruvia::task_scope work(connected.worker());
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
        const auto executor = connected.db().with_options({.timeout_ = std::chrono::seconds(5)});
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

}  // namespace query_cache_test
