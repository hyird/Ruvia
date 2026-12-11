#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "db_config_storage.h"
#include "db_query_plan.h"
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

// Every result shape, so cache-id removal can name each entry of one id.
inline constexpr std::array db_cache_shapes{db_cache_shape::rows, db_cache_shape::one, db_cache_shape::exists, db_cache_shape::count};

// The key part naming each result shape, indexed by its value.
inline constexpr std::array<std::string_view, db_cache_shapes.size()> db_cache_shape_tags{"rows", "one", "exists", "count"};

[[nodiscard]] constexpr std::string_view db_cache_shape_tag(db_cache_shape shape) noexcept {
    return db_cache_shape_tags[static_cast<std::size_t>(shape)];
}

// The key prefix of one alias's cache entries.
[[nodiscard]] std::string db_cache_prefix(std::string_view name_space, std::string_view alias, const db_config_storage& config);

// Builds the backing-store generation counter key for a normalized tag (`__global__` for namespace-wide invalidation).
[[nodiscard]] std::string db_cache_generation_key(std::string_view prefix, std::string_view normalized_tag);

// Extracts normalized SQL table tags referenced by a SELECT/CTE read query or modified by an execute/DDL/write SQL statement.
void extract_sql_read_tags(std::string_view sql, std::vector<std::string>& out_tags);
void extract_sql_write_tags(std::string_view sql, std::vector<std::string>& out_tags, bool& out_wildcard);

// Key functions take the immutable prefix already built for this cache owner.
void append_db_cache_id_keys(std::vector<std::string>& keys, std::string_view prefix, std::string_view id);
[[nodiscard]] std::string db_cache_key(std::string_view prefix, std::string_view id, db_cache_shape shape, std::string_view sql, std::span<const db_value> params, db_driver driver);

// The deferred database statement behind a cached step.
class db_cache_query final {
public:
    db_cache_query(const db_query_backend& backend, std::string sql, std::vector<db_value> params, std::optional<db_statement_policy> policy = std::nullopt) noexcept :
        backend_(backend),
        sql_(std::move(sql)),
        params_(std::move(params)),
        policy_(policy) {}

    db_cache_query(const db_cache_query&) = delete;
    db_cache_query& operator=(const db_cache_query&) = delete;
    db_cache_query(db_cache_query&&) noexcept = default;
    db_cache_query& operator=(db_cache_query&&) = delete;

    [[nodiscard]] std::string_view sql() const noexcept {
        return sql_;
    }

    // The returned task owns the statement and the options it runs under.
    [[nodiscard]] task<db_rows> operator()(operation_options options) &&;

private:
    db_query_backend backend_;
    std::string sql_;
    std::vector<db_value> params_;
    std::optional<db_statement_policy> policy_{std::nullopt};
};

// One database alias's query-result cache backed by a db_query_cache_store.
// Worker-local single-flight read-through with table/tag generation checks and CAS write-back.
class db_query_cache_state final {
public:
    db_query_cache_state(const worker_ref& worker_value, std::shared_ptr<db_query_cache_store> store, const db_cache_config_storage& config, std::string prefix, bool tracks_redis_io_metrics = false);
    ~db_query_cache_state();
    void close_now() noexcept;
    [[nodiscard]] task<void> join();
    void schedule_invalidate_writes(db_write_set writes) noexcept;
    // The SQL lease has returned; finish durable or possibly durable writes
    // even when ordinary cache operations have been stopped.
    [[nodiscard]] task<void> invalidate_committed_writes(const db_write_set& writes, request_io_metrics* io_metrics);
    [[nodiscard]] std::optional<std::string> key(const db_query& query, const db_statement& statement, db_driver driver);
    // Serves the step from the cache if generations match, or reads from `database` and stores via atomic CAS.
    [[nodiscard]] task<db_rows> wrap(std::optional<std::chrono::milliseconds> duration, std::string key, std::vector<std::string> tags, db_cache_query database, operation_options options, operation_deadline deadline);
    [[nodiscard]] task<void> remove(std::span<const std::string_view> ids, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    [[nodiscard]] task<void> invalidate_tags(std::span<const std::string_view> tags, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    [[nodiscard]] task<void> invalidate_sql(std::string_view sql, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    [[nodiscard]] task<void> clear(request_io_metrics* io_metrics, operation_options options, stop_token request_stop);

private:
    struct fill final {
        enum class phase : std::uint8_t { reading,
            checking,
            writing };

        explicit fill(std::string key) :
            key_(std::move(key)) {}

        const std::string key_;
        stop_source done_;
        std::string encoded_bytes_;
        phase phase_{phase::reading};
        bool awaited_{false};
        bool invalidated_{false};
    };
    using fill_pointer = std::shared_ptr<fill>;
    class fill_lead;

    void require_open() const;
    void require_running(const stop_token& stop) const;
    void check_wait(sleep_status status, const stop_source& signal, const stop_token& stop, const operation_deadline& deadline) const;
    task<db_rows> query(std::string key, std::chrono::milliseconds duration, std::vector<std::string> entry_tags, db_cache_query database, operation_options options, operation_deadline deadline);
    void unlist_fill(const fill& ended) noexcept;
    [[nodiscard]] task<void> invalidate(std::optional<std::vector<std::string>> keys, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    enum class invalidation_context : std::uint8_t { ordinary,
        committed_write };
    [[nodiscard]] task<void> advance_generations(std::vector<std::string> keys, bool ignore_errors, request_io_metrics* io_metrics, operation_options options, stop_token request_stop, invalidation_context context = invalidation_context::ordinary);
    static task<void> run_scheduled_write_invalidation(db_query_cache_state& self, db_write_set owned_writes);

    bool closed_{false};
    stop_source stop_;
    const worker_ref& worker_;
    std::chrono::milliseconds duration_;
    bool ignore_errors_;
    bool tracks_redis_io_metrics_;
    std::string prefix_;
    std::shared_ptr<db_query_cache_store> store_;
    std::unordered_map<std::string_view, fill_pointer> fills_;
    task_scope maintenance_scope_;
};

}  // namespace ruvia::detail
