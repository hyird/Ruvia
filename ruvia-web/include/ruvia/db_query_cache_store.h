#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "ruvia/checked_integer.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"

namespace ruvia {

#ifdef RUVIA_ENABLE_REDIS
class redis_executor;
#endif

struct db_cache_generation_expectation final {
    std::string generation_key_{};
    std::uint64_t expected_generation_{0};
};

struct db_memory_query_cache_options final {
    positive_size capacity_{4096};
    positive_size shard_count_{16};
    positive_size max_entry_bytes_{1024 * 1024};
    positive_size max_generation_keys_{65536};
};

// One atomic read. A miss has a null value_ but still includes every requested
// generation, in order, with zero for counters that do not exist yet.
struct db_cache_snapshot final {
    std::shared_ptr<const std::string> value_{};
    std::vector<std::uint64_t> generations_{};
};

class db_query_cache_store {
public:
    virtual ~db_query_cache_store() = default;
    db_query_cache_store(const db_query_cache_store&) = delete;
    db_query_cache_store& operator=(const db_query_cache_store&) = delete;
    db_query_cache_store(db_query_cache_store&&) = delete;
    db_query_cache_store& operator=(db_query_cache_store&&) = delete;

    // Identifier of the backing store kind ("memory", "redis", or "custom").
    [[nodiscard]] virtual std::string_view backend_name() const noexcept {
        return "custom";
    }

    // Both reads accept nullopt for a generations-only snapshot. Only the
    // synchronous read can return nullopt: the store requires asynchronous I/O.
    [[nodiscard]] virtual std::optional<db_cache_snapshot> get_shared(std::optional<std::string_view>, std::span<const std::string_view> = {}) const {
        return std::nullopt;
    }

    // Owning asynchronous inputs prevent cold-coroutine overrides from dangling
    // across suspension points.
    [[nodiscard]] virtual task<db_cache_snapshot> get(
        std::optional<std::string> key,
        std::vector<std::string> generation_keys = {},
        operation_options options = {}) = 0;
    [[nodiscard]] virtual task<void> remove(std::string key, operation_options options = {}) = 0;
    [[nodiscard]] virtual task<void> remove_many(std::vector<std::string> keys, operation_options options = {});
    [[nodiscard]] virtual task<void> clear_prefix(std::string prefix, operation_options options = {}) = 0;
    // Account for the entire read reply, including the generation counters.
    [[nodiscard]] virtual bool accepts_entry_size(std::size_t size, std::size_t generation_count = 0) const noexcept = 0;

    // Atomically stores `(key, value, ttl)` only if every `(generation_key_, expected_generation_)`
    // matches the current generation in the backing store. Returns false on CAS mismatch.
    [[nodiscard]] virtual task<bool> compare_and_set(
        std::string key,
        std::string value,
        timeout_duration ttl,
        std::vector<db_cache_generation_expectation> expected_generations,
        operation_options options = {}) = 0;

    // Atomically advances the generation counter for each generation key in `generation_keys`.
    [[nodiscard]] virtual task<void> advance_generations(
        std::vector<std::string> generation_keys,
        operation_options options = {}) = 0;

protected:
    db_query_cache_store() = default;
};

[[nodiscard]] std::shared_ptr<db_query_cache_store> make_memory_query_cache_store(db_memory_query_cache_options options = {});

#ifdef RUVIA_ENABLE_REDIS
// Generation keys are persistent by default (std::nullopt) to preserve CAS
// monotonicity. Supply an explicit generation_ttl only if you deliberately
// want generation keys to expire after inactivity.
[[nodiscard]] std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(
    const redis_executor& redis,
    std::optional<timeout_duration> generation_ttl = std::nullopt);
#endif

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
