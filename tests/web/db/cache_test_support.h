#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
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
#include <utility>
#include <vector>

#include <asio/buffer.hpp>
#include <asio/co_spawn.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include "db_test_harness.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_repository.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "worker_task_fixture.h"

namespace query_cache_test {

RUVIA_DB_ENTITY(record, "records", ruvia::db_column<"v", std::string>);

inline constexpr std::string_view cache_id = "item";
inline constexpr std::chrono::milliseconds cache_lifetime = std::chrono::minutes(1);

// Every read names the same cache id; each result shape stores its own entry.
inline ruvia::task<std::string> read_one(const ruvia::db_executor& executor) {
    const auto row = co_await executor.repository<record>().query_builder().cache({.id_ = cache_id, .duration_ = cache_lifetime}).get_first();
    co_return row ? std::string(std::string_view(row->get<"v">())) : std::string("missing");
}

inline ruvia::task<bool> read_exists(const ruvia::db_executor& executor) {
    return executor.repository<record>().query_builder().cache({.id_ = cache_id, .duration_ = cache_lifetime}).get_exists();
}

inline ruvia::task<std::uint64_t> read_count(const ruvia::db_executor& executor) {
    return executor.repository<record>().query_builder().cache({.id_ = cache_id, .duration_ = cache_lifetime}).get_count();
}

inline ruvia::task<std::vector<std::string>> read_many(const ruvia::db_executor& executor, std::string_view id = cache_id) {
    const auto rows = co_await executor.repository<record>().query_builder().cache({.id_ = id, .duration_ = cache_lifetime}).get_many();
    std::vector<std::string> values{};
    for (std::size_t index = 0; index < rows.size(); ++index) {
        values.emplace_back(std::string_view(rows[index].get<"v">()));
    }
    co_return values;
}

inline ruvia::task<std::string> read_sql_cached(const ruvia::db_executor& executor, std::string_view parameter) {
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

inline ruvia::task<void> read_sql_into(ruvia::db_executor executor, std::string_view parameter, read_outcome& outcome) {
    try {
        outcome.value_ = co_await read_sql_cached(executor, parameter);
    } catch (const ruvia::db_error& error) {
        outcome.error_ = error.code();
    }
    outcome.done_ = true;
}

inline ruvia::task<void> read_many_into(ruvia::db_executor executor, read_outcome& outcome) {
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
inline ruvia::task<void> wait_until(const ruvia::worker_ref& worker, predicate_type ready) {
    const auto give_up = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!ready()) {
        if (std::chrono::steady_clock::now() > give_up) {
            throw std::runtime_error("query cache test condition was not reached");
        }
        (void)co_await ruvia::sleep_for(worker, std::chrono::milliseconds(1));
    }
}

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

template <typename callback_type>
inline void run_cached_client(const ruvia::db_config& config, callback_type&& callback) {
    decltype(auto) io = ruvia::test::new_test_io_context();
    ruvia::event_loop_attachment attachment(io);
    ruvia::db_client client(attachment.loop(), config, std::make_shared<memory_query_cache_store>(), ruvia::db_cache_config{});
    ruvia::test::drive_backend_client(attachment, client, std::forward<callback_type>(callback));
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

}  // namespace query_cache_test
