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
#include <system_error>
#include <utility>
#include <vector>

#include "capability/worker_capabilities.h"
#include "redis/command/redis_codec.h"
#include "redis/connection/redis_registry.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/decimal_text.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/operation_options.h"
#include "ruvia/redis_executor.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "sql/cache/db_query_cache.h"
#include "sql/cache/db_query_cache_internal.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] db_error translate_redis_cache_error(const redis_error& error) {
    const auto code = error.code();
    backend_error_code mapped = backend_error_code::io_error;
    if (code == std::errc::timed_out) {
        mapped = backend_error_code::timeout;
    } else if (code == std::errc::operation_canceled) {
        mapped = backend_error_code::cancelled;
    } else if (code.category() == make_error_code(backend_error_code::io_error).category()) {
        mapped = static_cast<backend_error_code>(code.value());
    }
    return db_error(mapped, std::nullopt, error.what());
}

// Local results bypass Redis admission but still observe cancellation at task start.
template <typename result_type>
task<result_type> local_cache_result(operation_options options) {
    check_cache_operation(options, operation_deadline(options.timeout_));
    co_return result_type();
}

void check_delete_count(std::int64_t removed, std::size_t requested) {
    if (removed < 0 || std::cmp_greater(removed, requested)) {
        throw db_error(backend_error_code::protocol_error, std::nullopt, "unexpected Redis query cache DEL count");
    }
}

task<void> finish_delete(task<std::int64_t> op, std::size_t requested) {
    try {
        check_delete_count(co_await std::move(op), requested);
    } catch (const redis_error& error) {
        throw translate_redis_cache_error(error);
    }
}

[[nodiscard]] task<std::int64_t> start_redis_delete_batch(
    const redis_executor& redis,
    std::span<const std::string> keys,
    operation_options options) {
    static constexpr std::size_t inline_capacity = 64;
    if (keys.size() <= inline_capacity) {
        std::array<std::string_view, inline_capacity> inline_views;
        for (std::size_t i = 0; i < keys.size(); ++i) {
            inline_views[i] = keys[i];
        }
        return redis.with_options(std::move(options)).del(std::span<const std::string_view>(inline_views.data(), keys.size()));
    }
    std::vector<std::string_view> heap_views;
    heap_views.reserve(keys.size());
    for (const auto& key : keys) {
        heap_views.emplace_back(key);
    }
    return redis.with_options(std::move(options)).del(heap_views);
}

task<void> clear_redis_pattern(redis_executor redis, std::string prefix, operation_options options) {
    const operation_deadline deadline_value(options.timeout_);
    constexpr std::string_view metacharacters = "*?[]\\";
    const auto prefix_size = prefix.size();
    const auto first = prefix.find_first_of(metacharacters);
    std::string escaped;
    if (first != std::string::npos) {
        escaped.reserve(prefix_size + 2);
        escaped.append(prefix, 0, first);
        for (const char ch : std::string_view(prefix).substr(first)) {
            if (metacharacters.find(ch) != std::string_view::npos) {
                escaped.push_back('\\');
            }
            escaped.push_back(ch);
        }
    }
    auto& pattern = first == std::string::npos ? prefix : escaped;
    pattern.push_back('*');
    const std::string_view literal(prefix.data(), prefix_size);
    std::optional<redis_scan_cursor> cursor;
    try {
        do {
            std::optional<redis_scan_result> result;
            result.emplace(co_await redis.with_options(remaining_cache_options(options, deadline_value)).scan({.cursor_ = cursor, .match_ = std::string_view(pattern), .count_ = 256}));
            if (deadline_value.expired()) {
                throw_db_cache_timeout();
            }
            cursor = result->next_cursor();
            if (!result->entries().empty()) {
                // A malformed SCAN page must never turn into an unrelated DEL.
                for (const auto& key : result->entries()) {
                    if (!key.starts_with(literal)) {
                        throw db_error(backend_error_code::protocol_error, std::nullopt, "Redis query cache SCAN returned a key outside the requested prefix");
                    }
                }
                const auto requested = result->entries().size();
                auto deletion = start_redis_delete_batch(redis, result->entries(), remaining_cache_options(options, deadline_value));
                result.reset();
                check_delete_count(co_await std::move(deletion), requested);
                if (deadline_value.expired()) {
                    throw_db_cache_timeout();
                }
            }
        } while (cursor);
    } catch (const redis_error& error) {
        throw translate_redis_cache_error(error);
    }
}

}  // namespace

class redis_query_cache_store final : public db_query_cache_store {
public:
    explicit redis_query_cache_store(const redis_executor& redis, std::optional<timeout_duration> generation_ttl) :
        max_entry_reply_bytes_(redis_client_runtime::executor_config(redis).max_reply_bytes_),
        redis_(redis.with_options({})),
        generation_ttl_ms_(format_optional_generation_ttl(generation_ttl)),
        // MGET returns nil for a non-string key, indistinguishable from a
        // missing generation. GET must reject that fence, not revive epoch 0.
        snapshot_script_(
            "local values = {}; "
            "for i, k in ipairs(KEYS) do values[i] = redis.call('GET', k) end; "
            "return values"),
        cas_script_(
            "for i = 2, #KEYS do "
            "local cur = redis.call('GET', KEYS[i]); "
            "if not cur then cur = '0' end; "
            "if cur ~= ARGV[i + 1] then return 0 end; "
            "end; "
            "redis.call('SET', KEYS[1], ARGV[1], 'PX', ARGV[2]); "
            "return 1"),
        // Redis scripts isolate commands but do not roll back a failed INCR.
        // Validate the entire batch, including repeated keys, before writing.
        // Compare the high digits as text: Lua numbers cannot hold INT64_MAX.
        advance_script_(
            "local counts = {}; "
            "for _, k in ipairs(KEYS) do counts[k] = (counts[k] or 0) + 1 end; "
            "local max = '9223372036854775807'; "
            "for k, n in pairs(counts) do "
            "local v = redis.call('GET', k); "
            "if v and v ~= '0' then "
            "if #v > #max or not v:match('^[1-9]%d*$') then return redis.error_reply('ERR invalid generation') end; "
            "if #v == #max and (v > max or (v:sub(1,6) == max:sub(1,6) and tonumber(max:sub(7)) - tonumber(v:sub(7)) < n)) then "
            "return redis.error_reply('ERR generation overflow') end; "
            "end; "
            "end; "
            "for i = 1, #KEYS do "
            "redis.call('INCR', KEYS[i]); "
            "if ARGV[1] then redis.call('PEXPIRE', KEYS[i], ARGV[1]) else redis.call('PERSIST', KEYS[i]) end; "
            "end; "
            "return #KEYS") {}

    std::string_view backend_name() const noexcept override {
        return "redis";
    }

    task<db_cache_snapshot> get(std::optional<std::string> key, std::vector<std::string> generation_keys, operation_options options) override {
        if (!key && generation_keys.empty()) {
            return local_cache_result<db_cache_snapshot>(std::move(options));
        }
        // Snapshot the payload and its fences in one atomic operation.
        std::vector<std::string_view> keys;
        keys.reserve((key ? 1U : 0U) + generation_keys.size());
        if (key) {
            keys.emplace_back(*key);
        }
        for (const auto& gen_key : generation_keys) {
            keys.emplace_back(gen_key);
        }
        try {
            auto op = redis_.with_options(std::move(options)).eval_script(snapshot_script_, keys);
            return finish_get(std::move(op), key.has_value(), keys.size());
        } catch (const redis_error& error) {
            throw translate_redis_cache_error(error);
        }
    }

    task<void> remove(std::string key, operation_options options) override {
        try {
            return finish_delete(redis_.with_options(std::move(options)).del(key), 1);
        } catch (const redis_error& error) {
            throw translate_redis_cache_error(error);
        }
    }

    task<void> remove_many(std::vector<std::string> keys, operation_options options) override {
        if (keys.empty()) {
            return local_cache_result<void>(std::move(options));
        }
        try {
            return finish_delete(start_redis_delete_batch(redis_, keys, std::move(options)), keys.size());
        } catch (const redis_error& error) {
            throw translate_redis_cache_error(error);
        }
    }

    task<void> clear_prefix(std::string prefix, operation_options options) override {
        return clear_redis_pattern(redis_, std::move(prefix), std::move(options));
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
        const auto counter = resp_bulk_serialized_size(std::numeric_limits<std::int64_t>::digits10 + 1);
        return header <= remaining && generation_count <= (remaining - header) / counter;
    }

    task<bool> compare_and_set(
        std::string key,
        std::string value,
        timeout_duration ttl,
        std::vector<db_cache_generation_expectation> expected_generations,
        operation_options options) override {
        const auto ttl_ms = ceil_milliseconds(ttl.value());
        if (ttl_ms <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("database query cache TTL must be positive");
        }
        if (!accepts_entry_size(value.size(), expected_generations.size())) {
            return local_cache_result<bool>(std::move(options));
        }
        std::vector<std::string_view> keys;
        keys.reserve(1 + expected_generations.size());
        keys.emplace_back(key);
        for (const auto& expectation : expected_generations) {
            keys.emplace_back(expectation.generation_key_);
        }

        std::vector<std::string> owned_numbers;
        owned_numbers.reserve(1 + expected_generations.size());
        owned_numbers.push_back(std::to_string(ttl_ms.count()));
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
        try {
            auto op = redis_.with_options(std::move(options)).eval_script(cas_script_, keys, args);
            return finish_cas(std::move(op));
        } catch (const redis_error& error) {
            throw translate_redis_cache_error(error);
        }
    }

    task<void> advance_generations(std::vector<std::string> generation_keys, operation_options options) override {
        return advance(generation_keys, std::move(options), {});
    }

    static task<void> advance_committed(db_query_cache_store& store, std::vector<std::string> generation_keys, operation_options options) {
        auto& self = static_cast<redis_query_cache_store&>(store);
        const auto& worker = self.redis_.worker();
        return self.advance(generation_keys, std::move(options), active_retained_io_token(asio_executor(worker).context(), worker));
    }

private:
    task<void> advance(std::span<const std::string> generation_keys, operation_options options, retained_io_token retained_io) {
        if (generation_keys.empty()) {
            return local_cache_result<void>(std::move(options));
        }
        std::vector<std::string_view> key_views;
        key_views.reserve(generation_keys.size());
        for (const auto& key : generation_keys) {
            key_views.emplace_back(key);
        }
        try {
            std::array<std::string_view, 1> args{};
            std::span<const std::string_view> arg_span{};
            if (generation_ttl_ms_.has_value()) {
                args[0] = *generation_ttl_ms_;
                arg_span = args;
            }
            auto op = redis_executor_access::eval_script(redis_.with_options(std::move(options)), advance_script_, key_views, arg_span, retained_io);
            return finish_advance(std::move(op), generation_keys.size());
        } catch (const redis_error& error) {
            throw translate_redis_cache_error(error);
        }
    }

    static std::optional<std::string> format_optional_generation_ttl(std::optional<timeout_duration> ttl) {
        if (!ttl.has_value()) {
            return std::nullopt;
        }
        const auto ttl_ms = ceil_milliseconds(ttl->value());
        if (ttl_ms <= std::chrono::milliseconds::zero()) {
            throw std::invalid_argument("Redis query cache generation TTL must be positive");
        }
        return std::to_string(ttl_ms.count());
    }

    static task<db_cache_snapshot> finish_get(task<redis_value> op, bool has_key, std::size_t count) {
        try {
            auto reply = co_await std::move(op);
            auto values = redis_value_array(reply);
            if (values.size() != count) {
                throw db_error(backend_error_code::protocol_error, std::nullopt, "Redis query cache snapshot count mismatch");
            }
            db_cache_snapshot result;
            if (has_key) {
                if (auto value = decode_redis_optional_string(std::move(values.front()))) {
                    result.value_ = std::make_shared<const std::string>(std::move(*value));
                }
                values = values.subspan(1);
            }
            result.generations_.reserve(values.size());
            for (const auto& item : values) {
                if (item.is_null()) {
                    result.generations_.push_back(0);
                    continue;
                }
                // CAS compares decimal text and INCR requires a canonical signed
                // 64-bit integer. Do not alias a malformed fence to a valid one.
                require_redis_string_kind<redis_value::kind_type::bulk_string>(item);
                const auto text = item.string();
                const auto parsed = parse_integer<std::uint64_t>(text);
                if (!parsed || !std::in_range<std::int64_t>(*parsed) || (text.size() > 1 && text.front() == '0')) {
                    throw db_error(backend_error_code::protocol_error, std::nullopt, "Redis query cache generation value is invalid");
                }
                result.generations_.push_back(*parsed);
            }
            co_return result;
        } catch (const redis_error& error) {
            throw translate_redis_cache_error(error);
        }
    }

    static task<bool> finish_cas(task<redis_value> op) {
        std::int64_t result = 0;
        try {
            result = decode_redis_integer(co_await std::move(op));
        } catch (const redis_error& error) {
            throw translate_redis_cache_error(error);
        }
        if (result != 0 && result != 1) {
            throw db_error(backend_error_code::protocol_error, std::nullopt, "unexpected Redis query cache CAS result");
        }
        co_return result == 1;
    }

    static task<void> finish_advance(task<redis_value> op, std::size_t count) {
        std::int64_t advanced = 0;
        try {
            advanced = decode_redis_integer(co_await std::move(op));
        } catch (const redis_error& error) {
            throw translate_redis_cache_error(error);
        }
        if (!std::cmp_equal(advanced, count)) {
            throw db_error(backend_error_code::protocol_error, std::nullopt, "Redis query cache generation advance count mismatch");
        }
    }

    std::optional<std::size_t> max_entry_reply_bytes_;
    redis_executor redis_;
    std::optional<std::string> generation_ttl_ms_;
    const redis_script snapshot_script_;
    const redis_script cas_script_;
    const redis_script advance_script_;
};

std::unique_ptr<db_query_cache_state> make_redis_query_cache_state(
    const worker_ref& worker_value,
    const redis_executor& redis,
    const db_cache_config_storage& config,
    std::string prefix,
    redis_cache_binding binding) {
    if (!redis.worker().is_current()) {
        throw std::logic_error("Redis query cache store must be created on its bound worker");
    }
    static constexpr db_query_cache_state::redis_operations borrowed{nullptr};
    static constexpr db_query_cache_state::redis_operations hosted{&redis_query_cache_store::advance_committed};
    auto store = std::make_shared<redis_query_cache_store>(redis, std::nullopt);
    return std::make_unique<db_query_cache_state>(
        worker_value,
        std::move(store),
        config,
        std::move(prefix),
        binding == redis_cache_binding::hosted ? &hosted : &borrowed);
}

}  // namespace ruvia::detail

namespace ruvia {

std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(const redis_executor& redis, std::optional<timeout_duration> generation_ttl) {
    if (!redis.worker().is_current()) {
        throw std::logic_error("Redis query cache store must be created on its bound worker");
    }
    return std::make_shared<detail::redis_query_cache_store>(redis, generation_ttl);
}

}  // namespace ruvia
