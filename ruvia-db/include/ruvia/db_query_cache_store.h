#pragma once

#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "ruvia/operation_options.h"
#include "ruvia/task.h"

namespace ruvia {

// Pluggable storage backend for the database query-result cache.
//
// Virtual operations take owning key/value parameters so implementations may
// override them directly as lazy coroutines without dangling views. Fatal
// cancellation/closing errors (backend_error_code::cancelled /
// backend_error_code::closing or std::errc::operation_canceled) and allocation
// failures always propagate; other store errors follow
// db_cache_config::ignore_errors_.
class db_query_cache_store {
public:
    virtual ~db_query_cache_store() = default;

    db_query_cache_store(const db_query_cache_store&) = delete;
    db_query_cache_store& operator=(const db_query_cache_store&) = delete;
    db_query_cache_store(db_query_cache_store&&) = delete;
    db_query_cache_store& operator=(db_query_cache_store&&) = delete;

    // Fetch raw cached bytes for `key`, or std::nullopt on a miss.
    [[nodiscard]] virtual task<std::optional<std::string>> get(std::string key, operation_options options) = 0;

    // Store raw cached bytes for `key` with a positive time-to-live.
    [[nodiscard]] virtual task<void> set(std::string key, std::string value, std::chrono::milliseconds ttl, operation_options options) = 0;

    // Remove the given exact cache keys (non-empty).
    [[nodiscard]] virtual task<void> remove(std::vector<std::string> keys, operation_options options) = 0;

    // Remove every entry whose key starts with `prefix`.
    [[nodiscard]] virtual task<void> clear_prefix(std::string prefix, operation_options options) = 0;

    // Whether the store can safely store and read back an entry of
    // `encoded_bytes` payload bytes. Returning false skips caching that entry
    // without failing the query.
    [[nodiscard]] virtual bool accepts_entry_size(std::size_t encoded_bytes) const noexcept {
        (void)encoded_bytes;
        return true;
    }

protected:
    db_query_cache_store() noexcept = default;
};

#ifdef RUVIA_ENABLE_REDIS
class redis_executor;

// Creates the built-in Redis-backed query cache store borrowing `redis` on its
// owning worker.
[[nodiscard]] std::shared_ptr<db_query_cache_store> make_redis_query_cache_store(const redis_executor& redis);
#endif

}  // namespace ruvia
