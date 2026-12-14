#pragma once

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include <asio/io_context.hpp>

#include "db_config_storage.h"
#include "db_pool.h"
#include "db_query_cache.h"
#include "ruvia/db_executor.h"
#include "ruvia/operation_scope.h"
#include "ruvia/task.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"

#if defined(RUVIA_ENABLE_MARIADB) || defined(RUVIA_ENABLE_POSTGRESQL)

namespace ruvia {
class redis_executor;
}

namespace ruvia::detail {

class redis_client_runtime;
class redis_registry;

struct db_executor_access final {
    [[nodiscard]] static db_executor make_scoped(
        db_pool_ref_type client,
        ::ruvia::operation_scope& operation_scope,
        request_io_metrics* io_metrics,
        db_query_cache_state* cache,
        db_statement_policy statement_policy,
        const stop_token& request_stop) noexcept;

    [[nodiscard]] static db_executor make_scoped(
        const db_client& client,
        ::ruvia::operation_scope& operation_scope,
        request_io_metrics* io_metrics,
        const stop_token& request_stop);
};

class db_registry final {
public:
    db_registry(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config);
    db_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const db_definition> databases, redis_registry* redis = nullptr);
    db_registry(asio::io_context& io_context, const worker_ref& worker_value, const db_config& config, std::shared_ptr<db_query_cache_store> store, const db_cache_config& policy);
#ifdef RUVIA_ENABLE_REDIS
    db_registry(asio::io_context& io_context, const worker_ref& worker_value, const db_config& config, const redis_executor& redis, const db_cache_config& policy);
#endif
    ~db_registry();

    db_registry(const db_registry&) = delete;
    db_registry& operator=(const db_registry&) = delete;

    task<void> connect(operation_options options = {});
    void close_now() noexcept;
    // Join only after the owner has retired scopes that can still hand off writes.
    [[nodiscard]] task<void> join_after_operations() &;
    [[nodiscard]] bool empty() const noexcept;
    // `io_metrics` is the request's counter block, or null outside a request.
    [[nodiscard]] db_executor get(operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& request_stop = {}) const;
    [[nodiscard]] db_executor get(std::string_view alias, operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& request_stop = {}) const;

    template <typename driver_type>
    using pool_owner_ptr_type = std::unique_ptr<db_pool<driver_type>>;
#if defined(RUVIA_ENABLE_MARIADB) && defined(RUVIA_ENABLE_POSTGRESQL)
    using pool_owner_type = std::variant<pool_owner_ptr_type<mariadb_driver>, pool_owner_ptr_type<postgresql_driver>>;
#elif defined(RUVIA_ENABLE_MARIADB)
    using pool_owner_type = std::variant<pool_owner_ptr_type<mariadb_driver>>;
#else
    using pool_owner_type = std::variant<pool_owner_ptr_type<postgresql_driver>>;
#endif

private:
    void add(asio::io_context& io_context, const worker_ref& worker, db_config_storage config);

#ifdef RUVIA_ENABLE_REDIS
    struct pending_redis_cache final {
        redis_client_runtime& runtime_;
        db_cache_config_storage policy_;
        std::string prefix_;
    };
#endif

    struct entry_type final {
        explicit entry_type(pool_owner_type pool) noexcept;
        pool_owner_type pool_;
        std::unique_ptr<db_query_cache_state> cache_;
#ifdef RUVIA_ENABLE_REDIS
        std::optional<pending_redis_cache> pending_cache_{};
#endif
    };

    void attach_cache(std::size_t index, const worker_ref& worker_value, std::shared_ptr<db_query_cache_store> store, const db_cache_config_storage& policy, const db_config_storage& config, std::string_view alias);
#ifdef RUVIA_ENABLE_REDIS
    void attach_cache(std::size_t index, const worker_ref& worker_value, const redis_executor& redis, const db_cache_config_storage& policy, const db_config_storage& config, std::string_view alias);
#endif
    [[nodiscard]] db_executor executor(const entry_type& entry, operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& request_stop) const;

    worker_ref worker_;
    std::vector<entry_type> entries_;
    named_capability_index alias_index_;
#ifdef RUVIA_ENABLE_REDIS
    mutable operation_scope cache_scope_;
#endif
};

}  // namespace ruvia::detail

#endif
