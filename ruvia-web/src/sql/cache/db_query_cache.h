#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "ruvia/async_event.h"
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/db_query_result_cache.h"
#include "ruvia/db_result.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/value_or_task.h"
#include "ruvia/wait_result.h"
#include "ruvia/worker_ref.h"
#include "sql/execution/db_config_storage.h"
#include "sql/query/db_query_plan.h"

namespace ruvia {
class redis_executor;
}

namespace ruvia::detail {

// Every result shape, so cache-id removal can name each entry of one id.
inline constexpr std::array db_cache_shapes{db_cache_shape::rows, db_cache_shape::one, db_cache_shape::exists, db_cache_shape::count};

// The key part naming each result shape, indexed by its value.
inline constexpr std::array<std::string_view, db_cache_shapes.size()> db_cache_shape_tags{"rows", "one", "exists", "count"};

[[nodiscard]] constexpr std::string_view db_cache_shape_tag(db_cache_shape shape) noexcept {
    return db_cache_shape_tags[static_cast<std::size_t>(shape)];
}

// The logical key prefix of one database cache namespace (namespace + driver + database).
[[nodiscard]] std::string db_cache_prefix(std::string_view name_space, const db_config_storage& config);

// Builds a backing-store counter key from a normalized dependency tag.
[[nodiscard]] std::string db_cache_generation_key(std::string_view prefix, std::string_view normalized_tag);

// Normalized table tags modified by a DDL or DML statement.
void extract_sql_write_tags(std::string_view sql, std::vector<std::string>& out_tags, bool& out_wildcard, db_driver dialect = db_driver::unspecified);

// Key functions take the immutable prefix already built for this cache owner.
[[nodiscard]] std::string db_cache_key(std::string_view prefix, std::string_view id, db_cache_shape shape, std::string_view sql, std::span<const db_value> params, db_driver driver);

// The deferred database statement behind a cached step.
class db_cache_query final {
public:
    db_cache_query(
        const db_query_backend& backend,
        std::string sql,
        std::vector<db_value> params,
        std::optional<db_statement_policy> policy = std::nullopt,
        db_driver driver = db_driver::unspecified) noexcept :
        backend_(backend),
        sql_(std::move(sql)),
        params_(std::move(params)),
        policy_(policy),
        driver_(driver) {}

    db_cache_query(const db_cache_query&) = delete;
    db_cache_query& operator=(const db_cache_query&) = delete;
    db_cache_query(db_cache_query&&) noexcept = default;
    db_cache_query& operator=(db_cache_query&&) = delete;

    [[nodiscard]] std::string_view sql() const noexcept {
        return sql_;
    }

    [[nodiscard]] db_driver driver() const noexcept {
        return driver_;
    }

    // The returned task owns the statement and the options it runs under.
    [[nodiscard]] task<db_rows> operator()(operation_options options) &&;

private:
    db_query_backend backend_;
    std::string sql_;
    std::vector<db_value> params_;
    std::optional<db_statement_policy> policy_{std::nullopt};
    db_driver driver_{db_driver::unspecified};
};

// Called only once the database lease has been returned. Failure retains
// precedence even if starting or awaiting the invalidation itself fails.
[[nodiscard]] value_or_task<void> settle_db_writes(db_query_cache_state* cache, const db_write_set& writes, request_io_metrics* io_metrics, std::exception_ptr failure, const char* context);

// One database alias's query-result cache backed by a db_query_cache_store.
// Worker-local single-flight read-through with table/tag generation checks and CAS write-back.
class db_query_cache_state final {
public:
    // Only the built-in Redis store can batch removals. Only a provider
    // retained by the host can admit committed writes during shutdown.
    struct redis_operations final {
        task<void> (*remove_batch_)(db_query_cache_store&, std::span<const std::string>, const operation_options&, const operation_deadline&);
        task<void> (*advance_committed_)(db_query_cache_store&, std::vector<std::string>, operation_options);
    };

    db_query_cache_state(
        const worker_ref& worker_value,
        std::shared_ptr<db_query_cache_store> store,
        const db_cache_config_storage& config,
        std::string prefix,
        const redis_operations* redis = nullptr);
    ~db_query_cache_state();
    void close_now() noexcept;
    [[nodiscard]] task<void> join();
    void schedule_invalidate_writes(db_write_set writes) noexcept;
    // The SQL lease has returned; finish durable or possibly durable writes
    // even when ordinary cache operations have been stopped.
    [[nodiscard]] task<void> invalidate_committed_writes(const db_write_set& writes, request_io_metrics* io_metrics);
    [[nodiscard]] std::string key(std::string_view id, db_cache_shape shape, const db_statement& statement, db_driver driver) const;
    [[nodiscard]] std::optional<db_table_generation> table_generation(std::string_view table) const;
    // Called only by a running plan. A shared hit doesn't start a cache task.
    [[nodiscard]] value_or_task<db_rows> wrap(std::optional<std::chrono::milliseconds> duration, std::string key, std::vector<std::string> tags, db_cache_query database, operation_options options, operation_deadline deadline, std::optional<std::vector<std::string>> precomputed_read_tags);
    [[nodiscard]] task<void> remove(std::span<const std::string_view> ids, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    [[nodiscard]] task<void> invalidate_tags(std::span<const std::string_view> tags, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    [[nodiscard]] task<void> clear(request_io_metrics* io_metrics, operation_options options, stop_token request_stop);

private:
    struct transparent_string_hash final {
        using is_transparent = void;

        [[nodiscard]] std::size_t operator()(std::string_view value) const noexcept {
            return std::hash<std::string_view>{}(value);
        }
    };

    struct fill final {
        enum class phase : std::uint8_t { reading,
            checking,
            writing };

        fill(std::string key, std::vector<std::string> gen_keys) :
            key_(std::move(key)),
            gen_keys_(std::move(gen_keys)) {}

        const std::string key_;
        const std::vector<std::string> gen_keys_;
        async_event done_;
        std::optional<db_rows> shared_rows_{};
        phase phase_{phase::reading};
        bool awaited_{false};
        bool invalidated_{false};
    };
    using fill_pointer = std::shared_ptr<fill>;
    class fill_lead;

    void require_open() const;
    void require_running(const stop_token& stop) const;
    void check_wait(wait_status status, const async_event& done, const stop_token& stop, const operation_deadline& deadline) const;
    struct lookup final {
        std::chrono::steady_clock::time_point started_{std::chrono::steady_clock::now()};
        std::vector<std::string> gen_keys_;
        std::vector<std::string_view> gen_key_views_;
        // Disengaged only when the asynchronous lookup is still required.
        std::optional<std::vector<std::uint64_t>> generations_;
    };
    [[nodiscard]] std::optional<db_rows> consume_snapshot(lookup& read, db_cache_snapshot snapshot, std::span<const std::string> tags, const operation_options& options, const operation_deadline& deadline) const;
    [[nodiscard]] std::optional<db_rows> read_shared(lookup& read, std::string_view key, std::span<const std::string> tags, const operation_options& options, const operation_deadline& deadline) const;
    task<db_rows> query(std::string key, std::chrono::milliseconds duration, std::vector<std::string> entry_tags, lookup read, db_cache_query database, operation_options options, operation_deadline deadline);
    void index_fill_dependencies(fill& listed);
    void unindex_fill_dependencies(const fill& ended) noexcept;
    void unlist_fill(const fill& ended) noexcept;
    void invalidate_fills_by_generation_keys(std::span<const std::string> gen_keys) noexcept;
    [[nodiscard]] task<void> invalidate(std::optional<std::vector<std::string>> keys, std::vector<std::string> id_gen_keys, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    enum class invalidation_context : std::uint8_t { ordinary,
        committed_write };
    [[nodiscard]] task<void> advance_generations(std::vector<std::string> keys, bool ignore_errors, request_io_metrics* io_metrics, operation_options options, stop_token request_stop, invalidation_context context = invalidation_context::ordinary);
    static task<void> run_scheduled_write_invalidation(db_query_cache_state& self, db_write_set owned_writes);

    bool closed_{false};
    stop_source stop_;
    const worker_ref& worker_;
    std::chrono::milliseconds duration_;
    bool ignore_errors_;
    std::string prefix_;
    std::shared_ptr<db_query_cache_store> store_;
    const redis_operations* redis_;
    std::unordered_map<std::string_view, fill_pointer> fills_;
    std::unordered_map<std::string, std::vector<fill*>, transparent_string_hash, std::equal_to<>> fills_by_tag_;
    task_group maintenance_scope_;
};

#ifdef RUVIA_ENABLE_REDIS
enum class redis_cache_binding : std::uint8_t { borrowed,
    hosted };

[[nodiscard]] std::unique_ptr<db_query_cache_state> make_redis_query_cache_state(
    const worker_ref& worker_value,
    const redis_executor& redis,
    const db_cache_config_storage& config,
    std::string prefix,
    redis_cache_binding binding);
#endif

}  // namespace ruvia::detail
