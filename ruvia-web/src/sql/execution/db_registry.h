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

#include "ruvia/capability_scope.h"
#include "ruvia/db_executor.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"
#include "sql/cache/db_query_cache.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_pool.h"

#if defined(RUVIA_ENABLE_MARIADB) || defined(RUVIA_ENABLE_POSTGRESQL)

namespace ruvia {
class db_client;
class redis_executor;
}  // namespace ruvia

namespace ruvia::detail {

class redis_client_runtime;
class redis_registry;

struct db_executor_access final {
    [[nodiscard]] static db_executor make_scoped(const db_client& client, const const_worker_services& services);
};

// Single database pool + optional query-result cache runtime owned directly by
// standalone db_client (without a 1-entry db_registry wrapper) and db_migrator.
class db_client_runtime final {
public:
    template <typename driver_type>
    using pool_owner_ptr_type = std::unique_ptr<db_pool<driver_type>>;
#if defined(RUVIA_ENABLE_MARIADB) && defined(RUVIA_ENABLE_POSTGRESQL)
    using pool_owner_type = std::variant<pool_owner_ptr_type<mariadb_driver>, pool_owner_ptr_type<postgresql_driver>>;
#elif defined(RUVIA_ENABLE_MARIADB)
    using pool_owner_type = std::variant<pool_owner_ptr_type<mariadb_driver>>;
#else
    using pool_owner_type = std::variant<pool_owner_ptr_type<postgresql_driver>>;
#endif

    db_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config);
    db_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, const db_config& config, std::shared_ptr<db_query_cache_store> store, const db_cache_config& policy);
#ifdef RUVIA_ENABLE_REDIS
    db_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, const db_config& config, const redis_executor& redis, const db_cache_config& policy);
#endif
    ~db_client_runtime();

    db_client_runtime(const db_client_runtime&) = delete;
    db_client_runtime& operator=(const db_client_runtime&) = delete;

    [[nodiscard]] task<void> connect(operation_options options = {});
    void close_now() noexcept;
    [[nodiscard]] task<void> join_after_operations() &;
    [[nodiscard]] db_executor executor(capability_scope& scope, request_io_metrics* io_metrics, operation_options options = {}) const;
    [[nodiscard]] db_executor scoped_executor(const const_worker_services& services, stop_token client_stop = {}) const;

    [[nodiscard]] static pool_owner_type make_pool(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config);
    [[nodiscard]] static db_pool_ref_type pool_ref(const pool_owner_type& owner_value) noexcept;
    [[nodiscard]] static const db_config_storage& pool_config(const pool_owner_type& owner_value) noexcept;

private:
    worker_ref worker_;
    pool_owner_type pool_;
    std::unique_ptr<db_query_cache_state> cache_;
};

class db_registry final {
public:
    using pool_owner_type = db_client_runtime::pool_owner_type;

    db_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const db_definition> databases, const named_capability_index& aliases RUVIA_LIFETIMEBOUND, redis_registry* redis = nullptr);
    ~db_registry();

    db_registry(const db_registry&) = delete;
    db_registry& operator=(const db_registry&) = delete;

    task<void> connect(operation_options options = {});
    void close_now() noexcept;
    // Join only after the owner has retired scopes that can still hand off writes.
    [[nodiscard]] task<void> join_after_operations() &;
    [[nodiscard]] db_executor get(capability_scope& scope, request_io_metrics* io_metrics, std::optional<std::string_view> alias = {}) const;
    [[nodiscard]] db_executor get(const const_worker_services& services, std::optional<std::string_view> alias = {}) const;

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

    void attach_cache(std::size_t index, const worker_ref& worker_value, std::shared_ptr<db_query_cache_store> store, const db_cache_config_storage& policy, const db_config_storage& config);

    worker_ref worker_;
    std::vector<entry_type> entries_;
    const named_capability_index& alias_index_;
#ifdef RUVIA_ENABLE_REDIS
    mutable capability_scope cache_scope_;
#endif
    bool closing_{false};
};

}  // namespace ruvia::detail

#endif
