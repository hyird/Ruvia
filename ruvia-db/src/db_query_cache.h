#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "db_config_storage.h"
#include "db_query_plan.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

// Every result shape, so cache-id removal can name each entry of one id.
inline constexpr std::array db_cache_shapes{db_cache_shape::rows, db_cache_shape::one, db_cache_shape::exists, db_cache_shape::count};

// The key part naming each result shape, indexed by its value. An id-keyed
// entry stores the caller's id and this tag as separate key parts, so no user
// id can spell another id's shape.
inline constexpr std::array<std::string_view, db_cache_shapes.size()> db_cache_shape_tags{"rows", "one", "exists", "count"};

[[nodiscard]] constexpr std::string_view db_cache_shape_tag(db_cache_shape shape) noexcept {
    return db_cache_shape_tags[static_cast<std::size_t>(shape)];
}

// The key prefix of one alias's cache entries: everything that decides what a
// cached result means (namespace, alias, driver, server, database, user and
// TLS server name) digested into one key part.
[[nodiscard]] std::string db_cache_prefix(std::string_view name_space, std::string_view alias, const db_config_storage& config);

[[nodiscard]] std::string encode_db_cache_rows(const db_rows& rows);
[[nodiscard]] db_rows decode_db_cache_rows(std::string bytes_value);
// Key functions take the immutable prefix already built for this cache owner.
// Append all result shapes for one id, sharing the id digest.
void append_db_cache_id_keys(std::vector<std::string>& keys, std::string_view prefix, std::string_view id);
// Keyed by id and shape when the query names an id, otherwise by its SQL and parameters.
[[nodiscard]] std::string db_cache_key(std::string_view prefix, std::string_view id, db_cache_shape shape, std::string_view sql, std::span<const db_value> params, db_driver driver);

// The deferred database statement behind a cached step. On a cache hit it is
// destroyed without starting; on a miss it runs once on the plan's backend.
class db_cache_query final {
public:
    db_cache_query(const db_query_backend& backend, std::string sql, std::vector<db_value> params) noexcept :
        backend_(backend),
        sql_(std::move(sql)),
        params_(std::move(params)) {}

    db_cache_query(const db_cache_query&) = delete;
    db_cache_query& operator=(const db_cache_query&) = delete;
    db_cache_query(db_cache_query&&) noexcept = default;
    db_cache_query& operator=(db_cache_query&&) = delete;

    // The returned task owns the statement and the options it runs under.
    [[nodiscard]] task<db_rows> operator()(operation_options options) &&;

private:
    db_query_backend backend_;
    std::string sql_;
    std::vector<db_value> params_;
};

// One database alias's query-result cache backed by a db_query_cache_store.
// Worker-local: concurrent misses of one key on this worker share one fill.
struct shared_cache_bytes final {
    explicit shared_cache_bytes(std::string bytes) noexcept :
        bytes_(std::move(bytes)) {}

    static void release(void* raw) noexcept {
        auto* self = static_cast<shared_cache_bytes*>(raw);
        if (self->refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
            delete self;
        }
    }

    void* retain() noexcept {
        refs_.fetch_add(1, std::memory_order_relaxed);
        return this;
    }

    std::string bytes_;
    std::atomic<std::size_t> refs_{1};
};

struct shared_cache_bytes_deleter final {
    void operator()(shared_cache_bytes* ptr) const noexcept {
        if (ptr != nullptr) {
            shared_cache_bytes::release(ptr);
        }
    }
};
using shared_cache_bytes_ptr = std::unique_ptr<shared_cache_bytes, shared_cache_bytes_deleter>;

class db_query_cache_state final {
public:
    // `prefix` is the alias's db_cache_prefix().
    db_query_cache_state(const worker_ref& worker_value, std::shared_ptr<db_query_cache_store> store, const db_cache_config_storage& config, std::string prefix, bool tracks_redis_io_metrics = false);
    ~db_query_cache_state();
    void close_now() noexcept;
    [[nodiscard]] std::optional<std::string> key(const db_query& query, const db_statement& statement, db_driver driver);
    // Serves the step from the cache, or runs `database` and stores its rows.
    [[nodiscard]] task<db_rows> wrap(std::optional<std::chrono::milliseconds> duration, std::string key, db_cache_query database, operation_options options, operation_deadline deadline);
    // `io_metrics` is the request's counter block, or null outside a request;
    // `request_stop` is the caller request's cancellation, linked with options.
    [[nodiscard]] task<void> remove(std::span<const std::string_view> ids, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    [[nodiscard]] task<void> clear(request_io_metrics* io_metrics, operation_options options, stop_token request_stop);

private:
    // One read-through fill in flight: the caller that missed first (the
    // leader) runs the statement; later misses of the same full key wait for
    // its encoded result, or for its end without one, and then look again.
    // Shared, so a waiter still reads it after the leader's frame is gone.
    struct fill final {
        explicit fill(std::string_view key) :
            key_(key) {}

        std::string key_;
        // Signals the published result, or completion without one.
        stop_source done_;
        shared_cache_bytes_ptr result_;
        // A pending store can outlive the result already published to readers.
        std::optional<stop_source> write_done_;
        bool writing_{false};
        // A waiter joined, so the leader publishes its result in memory.
        bool awaited_{false};
        // Set when remove() or clear() invalidated this key while in flight.
        bool invalidated_{false};

        [[nodiscard]] const stop_source& completion() const noexcept {
            return write_done_ ? *write_done_ : done_;
        }
    };
    using fill_pointer = std::shared_ptr<fill>;
    class fill_lead;

    void require_open() const;
    void require_running(const stop_token& stop) const;
    void check_wait(sleep_status status, const stop_source& signal, const stop_token& stop, const operation_deadline& deadline) const;
    task<db_rows> query(std::string key, std::chrono::milliseconds duration, db_cache_query database, operation_options options, operation_deadline deadline);
    // Ends the fill if it is still the one listed for its key. Later misses
    // of that key no longer join it.
    void unlist_fill(const fill& ended) noexcept;
    [[nodiscard]] task<void> invalidate(std::optional<std::vector<std::string>> keys, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);

    bool closed_{false};
    stop_source stop_;
    const worker_ref& worker_;
    std::chrono::milliseconds duration_;
    bool always_enabled_;
    bool ignore_errors_;
    bool tracks_redis_io_metrics_;
    std::string prefix_;
    std::shared_ptr<db_query_cache_store> store_;
    // Keys borrow the immutable fill::key_ owned by each mapped fill_pointer.
    std::unordered_map<std::string_view, fill_pointer> fills_;
};

}  // namespace ruvia::detail
