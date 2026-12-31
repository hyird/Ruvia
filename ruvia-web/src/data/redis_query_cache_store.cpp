#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "redis/command/redis_codec.h"
#include "redis/connection/redis_registry.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/decimal_text.h"
#include "ruvia/operation_options.h"
#include "ruvia/redis_executor.h"
#include "ruvia/task.h"
#include "sql/cache/db_query_cache.h"
#include "sql/cache/db_query_cache_internal.h"

namespace ruvia::detail {

namespace {

task<void> completed_void_task() {
    co_return;
}

template <typename result_type>
task<void> discard_redis_result(task<result_type> op) {
    (void)co_await std::move(op);
}

[[nodiscard]] task<std::int64_t> start_redis_delete_batch(
    const redis_executor& redis,
    std::span<const std::string> keys,
    const operation_options& options,
    const operation_deadline& deadline_value) {
    static constexpr std::size_t inline_capacity = 64;
    if (keys.size() <= inline_capacity) {
        std::array<std::string_view, inline_capacity> inline_views;
        for (std::size_t i = 0; i < keys.size(); ++i) {
            inline_views[i] = keys[i];
        }
        return redis.with_options(remaining_cache_options(options, deadline_value)).del(std::span<const std::string_view>(inline_views.data(), keys.size()));
    }
    std::vector<std::string_view> heap_views;
    heap_views.reserve(keys.size());
    for (const auto& key : keys) {
        heap_views.emplace_back(key);
    }
    return redis.with_options(remaining_cache_options(options, deadline_value)).del(heap_views);
}

task<void> clear_redis_pattern(redis_executor redis, std::string pattern, operation_options options) {
    const operation_deadline deadline_value(options.timeout_);
    std::optional<redis_scan_cursor> cursor;
    do {
        std::optional<redis_scan_result> result;
        result.emplace(co_await redis.with_options(remaining_cache_options(options, deadline_value)).scan({.cursor_ = cursor, .match_ = std::string_view(pattern), .count_ = 256}));
        if (deadline_value.expired()) {
            throw_db_cache_timeout();
        }
        cursor = result->next_cursor();
        if (!result->entries().empty()) {
            auto deletion = start_redis_delete_batch(redis, result->entries(), options, deadline_value);
            result.reset();
            (void)co_await std::move(deletion);
            if (deadline_value.expired()) {
                throw_db_cache_timeout();
            }
        }
    } while (cursor);
}

[[nodiscard]] std::string redis_prefix_pattern(std::string prefix) {
    constexpr std::string_view metacharacters = "*?[]\\";
    const auto first = prefix.find_first_of(metacharacters);
    if (first == std::string::npos) {
        prefix.push_back('*');
        return prefix;
    }
    std::string pattern;
    pattern.reserve(prefix.size() + 2);
    pattern.append(prefix, 0, first);
    for (const char ch : std::string_view(prefix).substr(first)) {
        if (metacharacters.find(ch) != std::string_view::npos) {
            pattern.push_back('\\');
        }
        pattern.push_back(ch);
    }
    pattern.push_back('*');
    return pattern;
}

}  // namespace

class redis_query_cache_store final : public db_query_cache_store {
public:
    explicit redis_query_cache_store(const redis_executor& redis) :
        max_entry_reply_bytes_(redis_client_runtime::executor_config(redis).max_reply_bytes_),
        redis_(redis.with_options({})),
        cas_script_(
            "for i = 2, #KEYS do "
            "local cur = redis.call('GET', KEYS[i]); "
            "if not cur then cur = '0' end; "
            "if cur ~= ARGV[i + 1] then return 0 end; "
            "end; "
            "redis.call('SET', KEYS[1], ARGV[1], 'PX', ARGV[2]); "
            "return 1"),
        advance_script_(
            "for i = 1, #KEYS do "
            "redis.call('INCR', KEYS[i]); "
            "end; "
            "return #KEYS") {}

    task<db_cache_snapshot> get(std::optional<std::string> key, std::vector<std::string> generation_keys, operation_options options) override {
        if (!key && generation_keys.empty()) {
            return empty_snapshot();
        }
        // MGET snapshots the payload and its fences in one Redis operation.
        std::vector<std::string_view> keys;
        keys.reserve((key ? 1U : 0U) + generation_keys.size());
        if (key) {
            keys.emplace_back(*key);
        }
        for (const auto& gen_key : generation_keys) {
            keys.emplace_back(gen_key);
        }
        auto op = redis_.with_options(std::move(options)).mget(keys);
        return finish_get(std::move(op), keys.size(), key.has_value());
    }

    task<bool> set(std::string key, std::string value, std::chrono::milliseconds ttl, operation_options options) override {
        auto op = redis_.with_options(std::move(options)).set(key, value, {.expiration_ = redis_set_expiration::expires_after(ttl)});
        return finish_set(std::move(op));
    }

    task<void> remove(std::string key, operation_options options) override {
        const std::string_view keys[]{key};
        return discard_redis_result(redis_.with_options(std::move(options)).del(std::span<const std::string_view>(keys)));
    }

    [[nodiscard]] task<void> remove_batch(std::span<const std::string> keys, const operation_options& options, const operation_deadline& deadline_value) {
        if (keys.empty()) {
            return completed_void_task();
        }
        return discard_redis_result(start_redis_delete_batch(redis_, keys, options, deadline_value));
    }

    task<void> clear_prefix(std::string prefix, operation_options options) override {
        return clear_redis_pattern(redis_, redis_prefix_pattern(std::move(prefix)), std::move(options));
    }

    bool accepts_entry_size(std::size_t encoded_bytes, std::size_t generation_count) const noexcept override {
        if (!max_entry_reply_bytes_) {
            return true;
        }
        const auto payload = try_resp_bulk_serialized_size(encoded_bytes);
        if (!payload || *payload > *max_entry_reply_bytes_ || generation_count == (std::numeric_limits<std::size_t>::max)()) {
            return false;
        }
        // A counter can grow before the next read, even for a stale entry.
        const auto remaining = *max_entry_reply_bytes_ - *payload;
        const auto header = resp_header_serialized_size(1 + generation_count);
        const auto counter = resp_bulk_serialized_size(std::numeric_limits<std::uint64_t>::digits10 + 1);
        return header <= remaining && generation_count <= (remaining - header) / counter;
    }

    task<bool> compare_and_set(
        std::string key,
        std::string value,
        std::chrono::milliseconds ttl,
        std::vector<db_cache_generation_expectation> expected_generations,
        operation_options options) override {
        std::vector<std::string_view> keys;
        keys.reserve(1 + expected_generations.size());
        keys.emplace_back(key);
        for (const auto& expectation : expected_generations) {
            keys.emplace_back(expectation.generation_key_);
        }

        std::vector<std::string> owned_numbers;
        owned_numbers.reserve(1 + expected_generations.size());
        owned_numbers.push_back(std::to_string(ttl.count()));
        for (const auto& expectation : expected_generations) {
            owned_numbers.push_back(std::to_string(expectation.expected_generation_));
        }

        std::vector<std::string_view> args;
        args.reserve(2 + expected_generations.size());
        args.emplace_back(value);
        args.emplace_back(owned_numbers[0]);
        for (std::size_t i = 0; i < expected_generations.size(); ++i) {
            args.emplace_back(owned_numbers[1 + i]);
        }
        auto op = redis_.with_options(std::move(options)).eval_script(cas_script_, keys, args);
        return finish_cas(std::move(op));
    }

    task<void> advance_generations(std::vector<std::string> generation_keys, operation_options options) override {
        if (generation_keys.empty()) {
            return completed_void_task();
        }
        std::vector<std::string_view> key_views;
        key_views.reserve(generation_keys.size());
        for (const auto& key : generation_keys) {
            key_views.emplace_back(key);
        }
        auto op = redis_.with_options(std::move(options)).eval_script(advance_script_, key_views, std::span<const std::string_view>{});
        return finish_advance(std::move(op), generation_keys.size());
    }

private:
    static task<bool> finish_set(task<redis_set_result> op) {
        const auto result = co_await std::move(op);
        co_return result.applied();
    }

    static task<db_cache_snapshot> empty_snapshot() {
        co_return db_cache_snapshot{};
    }

    static task<db_cache_snapshot> finish_get(task<std::vector<std::optional<std::string>>> op, std::size_t expected_size, bool has_key) {
        auto values = co_await std::move(op);
        if (values.size() != expected_size) {
            throw db_error(backend_error_code::protocol_error, std::nullopt, "Redis MGET snapshot size mismatch");
        }
        db_cache_snapshot result;
        if (has_key && values.front()) {
            result.value_ = std::make_shared<const std::string>(std::move(*values.front()));
        }
        const std::size_t first = has_key ? 1U : 0U;
        result.generations_.reserve(values.size() - first);
        for (std::size_t index = first; index < values.size(); ++index) {
            const auto& item = values[index];
            if (!item) {
                result.generations_.push_back(0);
                continue;
            }
            const auto parsed = parse_integer<std::uint64_t>(*item);
            if (!parsed) {
                throw db_error(backend_error_code::protocol_error, std::nullopt, "Redis query cache generation value is invalid");
            }
            result.generations_.push_back(*parsed);
        }
        co_return result;
    }

    static task<bool> finish_cas(task<redis_value> op) {
        const auto result = decode_redis_integer(co_await std::move(op));
        if (result != 0 && result != 1) {
            throw redis_error(backend_error_code::protocol_error, "unexpected Redis query cache CAS result");
        }
        co_return result == 1;
    }

    static task<void> finish_advance(task<redis_value> op, std::size_t count) {
        const auto advanced = decode_redis_integer(co_await std::move(op));
        if (!std::cmp_equal(advanced, count)) {
            throw redis_error(backend_error_code::protocol_error, "Redis query cache generation advance count mismatch");
        }
    }

    std::optional<std::size_t> max_entry_reply_bytes_;
    redis_executor redis_;
    const redis_script cas_script_;
    const redis_script advance_script_;
};

namespace {

task<void> redis_query_cache_remove_batch(
    db_query_cache_store& store,
    std::span<const std::string> keys,
    const operation_options& options,
    const operation_deadline& deadline_value) {
    return static_cast<redis_query_cache_store&>(store).remove_batch(keys, options, deadline_value);
}

}  // namespace

std::unique_ptr<db_query_cache_state> make_redis_query_cache_state(
    const worker_ref& worker_value,
    const redis_executor& redis,
    const db_cache_config_storage& config,
    std::string prefix) {
    if (!redis.worker().is_current()) {
        throw std::logic_error("Redis query cache store must be created on its bound worker");
    }
    auto store = std::make_shared<redis_query_cache_store>(redis);
    return std::make_unique<db_query_cache_state>(
        worker_value,
        std::move(store),
        config,
        std::move(prefix),
        true,
        &redis_query_cache_remove_batch);
}

}  // namespace ruvia::detail

namespace ruvia {

std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(const redis_executor& redis) {
    if (!redis.worker().is_current()) {
        throw std::logic_error("Redis query cache store must be created on its bound worker");
    }
    return std::make_shared<detail::redis_query_cache_store>(redis);
}

}  // namespace ruvia
