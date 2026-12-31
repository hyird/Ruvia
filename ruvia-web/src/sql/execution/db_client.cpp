#include "ruvia/db_client.h"

#include <cstddef>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "client/client_lifecycle.h"
#include "data/connection_startup.h"
#include "host/config_validation.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "sql/cache/db_query_cache.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_pool.h"
#include "sql/execution/db_registry.h"
#include "transport/dns/dns_resolver.h"
#ifdef RUVIA_ENABLE_REDIS
#include "redis/connection/redis_registry.h"
#include "ruvia/redis_executor.h"
#endif

namespace ruvia::detail {

db_query_cache_registration_storage::db_query_cache_registration_storage(const db_query_cache_registration& source_value) :
    backend_(source_value.backend_),
    policy_(source_value.policy_) {
    if (const auto* store = std::get_if<std::shared_ptr<db_query_cache_store>>(&backend_)) {
        if (!*store) {
            throw std::invalid_argument("database query cache store must not be null");
        }
        return;
    }
#ifdef RUVIA_ENABLE_REDIS
    validate_capability_alias(std::get<std::string>(backend_), "database query cache Redis alias must not be empty");
#else
    throw std::invalid_argument("database query cache requires Redis support or a custom cache store");
#endif
}

db_config_storage::db_config_storage(const db_config& config) :
    driver_(config.driver_),
    tls_(config.tls_),
    pool_size_per_worker_(config.pool_size_per_worker_.value()),
    connect_timeout_(config.connect_timeout_),
    read_timeout_(config.read_timeout_),
    write_timeout_(config.write_timeout_),
    command_timeout_(config.command_timeout_),
    acquire_timeout_(config.acquire_timeout_),
    transaction_timeout_(config.transaction_timeout_),
    statement_policy_(config.statement_policy_) {
    switch (driver_) {
        case db_driver::mariadb:
#ifdef RUVIA_ENABLE_MARIADB
            port_ = 3306;
            break;
#else
            throw std::invalid_argument("MariaDB support is not enabled");
#endif
        case db_driver::postgresql:
#ifdef RUVIA_ENABLE_POSTGRESQL
            port_ = 5432;
            break;
#else
            throw std::invalid_argument("PostgreSQL support is not enabled");
#endif
        default:
            throw std::invalid_argument("database driver must be selected");
    }
    if (config.port_) {
        port_ = config.port_->value();
        ensure_non_zero_port(port_, "database port must not be zero");
    }
    if (statement_policy_ != db_statement_policy::cached && statement_policy_ != db_statement_policy::unnamed_one_shot) {
        throw std::invalid_argument("database statement policy is invalid");
    }
    validate_client_origin_host(config.host_, "database host must not be empty", "database host is invalid");
    // Both drivers pass these to C APIs as NUL-terminated strings.
    if (config.username_.find('\0') != std::string::npos || config.password_.find('\0') != std::string::npos || config.database_.find('\0') != std::string::npos) {
        throw std::invalid_argument("database credentials must not contain NUL bytes");
    }
    ensure_positive_optional_durations("configured database timeouts must be greater than zero", connect_timeout_, read_timeout_, write_timeout_, command_timeout_, acquire_timeout_, transaction_timeout_);
    host_ = config.host_;
    username_ = config.username_;
    password_ = config.password_;
    database_ = config.database_;
}

db_client_runtime::pool_owner_type db_client_runtime::make_pool(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config) {
    require_client_host_lookup(config.host_, worker_value);
    switch (config.driver_) {
        case db_driver::unspecified:
            std::terminate();
        case db_driver::mariadb:
#ifdef RUVIA_ENABLE_MARIADB
            return std::make_unique<db_pool<mariadb_driver>>(io_context, worker_value, std::move(config));
#else
            std::terminate();
#endif
        case db_driver::postgresql:
#ifdef RUVIA_ENABLE_POSTGRESQL
            return std::make_unique<db_pool<postgresql_driver>>(io_context, worker_value, std::move(config));
#else
            std::terminate();
#endif
    }
    std::terminate();
}

db_pool_ref_type db_client_runtime::pool_ref(const pool_owner_type& owner_value) noexcept {
    return std::visit([](const auto& value) {
        return value == nullptr ? db_pool_ref_type{} : db_pool_ref_type{value.get()};
    }, owner_value);
}

const db_config_storage& db_client_runtime::pool_config(const pool_owner_type& owner_value) noexcept {
    return std::visit([](const auto& value) noexcept -> const db_config_storage& {
        return value->config();
    }, owner_value);
}

db_client_runtime::db_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config) :
    worker_(worker_value),
    pool_(make_pool(io_context, worker_value, std::move(config))) {}

db_client_runtime::db_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, const db_config& config, std::shared_ptr<db_query_cache_store> store, const db_cache_config& policy) :
    db_client_runtime(io_context, worker_value, db_config_storage(config)) {
    if (!store) {
        throw std::invalid_argument("database query cache store must not be null");
    }
    const db_cache_config_storage policy_storage(policy);
    auto prefix = db_cache_prefix(policy_storage.key_prefix_, pool_config(pool_));
    cache_ = std::make_unique<db_query_cache_state>(worker_value, std::move(store), policy_storage, std::move(prefix));
}

#ifdef RUVIA_ENABLE_REDIS
db_client_runtime::db_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, const db_config& config, const redis_executor& redis, const db_cache_config& policy) :
    db_client_runtime(io_context, worker_value, db_config_storage(config)) {
    if (redis.worker().id() != worker_value.id()) {
        throw std::invalid_argument("database query cache Redis capability must belong to the same worker");
    }
    const db_cache_config_storage policy_storage(policy);
    auto prefix = db_cache_prefix(policy_storage.key_prefix_, pool_config(pool_));
    cache_ = make_redis_query_cache_state(worker_value, redis, policy_storage, std::move(prefix), redis_cache_binding::borrowed);
}
#endif

db_client_runtime::~db_client_runtime() = default;

task<void> db_client_runtime::connect(operation_options options) {
    if (!worker_.is_current()) {
        throw std::logic_error("worker cancellation registration must run on its bound worker");
    }
    const operation_deadline deadline(options.timeout_);
    options.timeout_ = deadline.timeout();
    co_await visit_db_pool(pool_ref(pool_), [&](auto& pool) {
        return pool.connect(options);
    });
}

void db_client_runtime::close_now() noexcept {
    if (cache_) {
        cache_->close_now();
    }
    visit_db_pool<db_pool_missing::ignore>(pool_ref(pool_), [](auto& pool) noexcept {
        pool.close_now();
    });
}

task<void> db_client_runtime::join_after_operations() & {
    co_await visit_db_pool(pool_ref(pool_), [](auto& pool) {
        return pool.join();
    });
    if (cache_) {
        co_await cache_->join();
    }
}

db_executor db_client_runtime::executor(capability_scope& scope, request_io_metrics* io_metrics, operation_options options) const {
    db_executor exec(pool_ref(pool_), scope, io_metrics, cache_.get(), pool_config(pool_).statement_policy_);
    exec.options_ = std::move(options);
    return exec;
}

db_executor db_client_runtime::scoped_executor(const const_worker_services& services, stop_token client_stop) const {
    db_executor exec(pool_ref(pool_), services.capability_scope(), services.io_metrics(), cache_.get(), pool_config(pool_).statement_policy_);
    exec.options_.timeout_ = services.handler_deadline().timeout();
    exec.options_.stop_token_ = std::move(client_stop);
    exec.request_stop_ = services.stop_token();
    return exec;
}

class db_client_state final : public std::enable_shared_from_this<db_client_state> {
public:
    db_client_state(worker_ref worker, const db_config& config);
    db_client_state(worker_ref worker, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy);
#ifdef RUVIA_ENABLE_REDIS
    db_client_state(worker_ref worker, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy);
#endif

    db_client_state(const db_client_state&) = delete;
    db_client_state& operator=(const db_client_state&) = delete;

    [[nodiscard]] client_lifecycle<db_client_state>& lifecycle() noexcept {
        return *lifecycle_;
    }
    void init_lifecycle() {
        lifecycle_.emplace(*this, worker_);
        if (worker_bound_cache_) {
            (void)lifecycle_->capability_scope();
        }
    }
    void request_stop() noexcept {
        if (lifecycle_) {
            lifecycle_->request_stop();
        }
    }
    [[nodiscard]] db_executor executor();
    [[nodiscard]] db_executor scoped_executor(const const_worker_services& services);

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    friend class client_lifecycle<db_client_state>;
    static constexpr std::string_view client_name{"database"};
    [[noreturn]] static void throw_not_ready();
    [[nodiscard]] db_client_runtime& backend() noexcept {
        return runtime_;
    }

    worker_ref worker_;
    db_client_runtime runtime_;
    // Retires scopes before backend storage and its allocator are destroyed.
    std::optional<client_lifecycle<db_client_state>> lifecycle_;
    bool worker_bound_cache_{false};
};

db_client_state::db_client_state(worker_ref worker, const db_config& config) :
    worker_(client_lifecycle<db_client_state>::require_worker(std::move(worker))),
    runtime_(asio_context(worker_), worker_, db_config_storage(config)) {}

db_client_state::db_client_state(worker_ref worker, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy) :
    worker_(client_lifecycle<db_client_state>::require_worker(std::move(worker))),
    runtime_(asio_context(worker_), worker_, config, std::move(cache_store), cache_policy) {}

#ifdef RUVIA_ENABLE_REDIS
db_client_state::db_client_state(worker_ref worker, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy) :
    worker_(client_lifecycle<db_client_state>::require_worker(std::move(worker))),
    runtime_(asio_context(worker_), worker_, config, cache_store, cache_policy),
    worker_bound_cache_(true) {}
#endif

void db_client_state::throw_not_ready() {
    throw std::logic_error("database client is not connected");
}

db_executor db_client_state::executor() {
    lifecycle().require_ready();
    return runtime_.executor(lifecycle().capability_scope(), nullptr, {.stop_token_ = lifecycle().token()});
}

db_executor db_client_state::scoped_executor(const const_worker_services& services) {
    lifecycle().require_ready();
    return runtime_.scoped_executor(services, lifecycle().token());
}

db_executor db_executor_access::make_scoped(const db_client& client, const const_worker_services& services) {
    return client.state_->scoped_executor(services);
}

}  // namespace ruvia::detail

namespace ruvia {

db_client::db_client(worker_ref worker, const db_config& config) :
    state_(std::make_shared<detail::db_client_state>(std::move(worker), config)) {
    state_->init_lifecycle();
}

db_client::db_client(worker_ref worker, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy) :
    state_(std::make_shared<detail::db_client_state>(std::move(worker), config, std::move(cache_store), cache_policy)) {
    state_->init_lifecycle();
}

#ifdef RUVIA_ENABLE_REDIS
db_client::db_client(worker_ref worker, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy) :
    state_(std::make_shared<detail::db_client_state>(std::move(worker), config, cache_store, cache_policy)) {
    state_->init_lifecycle();
}
#endif

db_client::~db_client() {
    state_->request_stop();
}

task<void> db_client::connect(operation_options options) & {
    return state_->lifecycle().connect(std::move(options));
}

db_executor db_client::executor() const& {
    return state_->executor();
}

void db_client::request_stop() & noexcept {
    state_->request_stop();
}

task<void> db_client::shutdown() & {
    return state_->lifecycle().shutdown();
}

const worker_ref& db_client::worker() const& noexcept {
    return state_->worker();
}

}  // namespace ruvia

namespace ruvia {

detail::db_registry::db_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const detail::db_definition> databases, const named_capability_index& aliases, redis_registry* redis) :
    worker_(worker_value),
    alias_index_(aliases)
#ifdef RUVIA_ENABLE_REDIS
    ,
    cache_scope_(worker_value)
#endif
{
    entries_.reserve(databases.size());
    for (const auto& definition : databases) {
        add(io_context, worker_value, definition.config_);
        if (definition.query_cache_) {
            const auto& cache = *definition.query_cache_;
#ifdef RUVIA_ENABLE_REDIS
            if (const auto* alias = std::get_if<std::string>(&cache.backend_)) {
                entries_.back().pending_cache_.emplace(pending_redis_cache{
                    .runtime_ = redis->runtime_for(*alias),
                    .policy_ = cache.policy_,
                    .prefix_ = db_cache_prefix(cache.policy_.key_prefix_, definition.config_),
                });
                continue;
            }
#else
            (void)redis;
#endif
            attach_cache(entries_.size() - 1, worker_value, std::get<std::shared_ptr<db_query_cache_store>>(cache.backend_), cache.policy_, definition.config_);
        }
    }
}

void detail::db_registry::attach_cache(std::size_t index, const worker_ref& worker_value, std::shared_ptr<db_query_cache_store> store, const db_cache_config_storage& policy, const db_config_storage& config) {
    if (!store) {
        throw std::invalid_argument("database query cache store must not be null");
    }
    auto prefix = db_cache_prefix(policy.key_prefix_, config);
    entries_[index].cache_ = std::make_unique<db_query_cache_state>(worker_value, std::move(store), policy, std::move(prefix));
}

detail::db_registry::~db_registry() = default;

detail::db_registry::entry_type::entry_type(pool_owner_type pool) noexcept :
    pool_(std::move(pool)) {}

void detail::db_registry::add(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config) {
    entries_.emplace_back(db_client_runtime::make_pool(io_context, worker_value, std::move(config)));
}

task<void> detail::db_registry::connect(operation_options options) {
    return connect_batch<max_concurrent_alias_connects>(worker_, entries_.size(), std::move(options),
        [this](std::size_t index, const operation_deadline& timeout, const stop_token& stop) {
        auto& entry = entries_[index];
#ifdef RUVIA_ENABLE_REDIS
        // Construction may precede worker startup. Bind the cache executor
        // on that worker, only once this alias has actually been admitted.
        if (entry.pending_cache_) {
            auto& pending = *entry.pending_cache_;
            pending.runtime_.general().retain_dns_during_shutdown();
            const auto executor = pending.runtime_.executor(cache_scope_, nullptr);
            entry.cache_ = make_redis_query_cache_state(pending.runtime_.worker(), executor, pending.policy_, std::move(pending.prefix_), redis_cache_binding::hosted);
            entry.pending_cache_.reset();
        }
#endif
        return visit_db_pool(db_client_runtime::pool_ref(entry.pool_), [&timeout, &stop](auto& pool) {
            return pool.connect({.timeout_ = timeout.timeout(), .stop_token_ = stop});
        });
    },
        [this](const stop_token& stop, const operation_deadline& timeout) {
        if (closing_) {
            throw db_error(backend_error_code::closing, std::nullopt, "database client is closing",
                db_error_info{.kind_ = db_error_kind::connection_lost});
        }
        if (stop.stop_requested()) {
            throw db_error(backend_error_code::cancelled, std::nullopt, "database connection cancelled");
        }
        if (timeout.expired()) {
            throw db_error(backend_error_code::timeout, std::nullopt, "database connection timed out");
        }
    },
        [this]() noexcept {
        for (auto& entry : entries_) {
            visit_db_pool<db_pool_missing::ignore>(db_client_runtime::pool_ref(entry.pool_), [](auto& pool) noexcept {
                pool.disconnect_all();
            });
        }
    });
}

void detail::db_registry::close_now() noexcept {
    closing_ = true;
    for (auto& entry : entries_) {
        if (entry.cache_) {
            entry.cache_->close_now();
        }
        visit_db_pool<db_pool_missing::ignore>(db_client_runtime::pool_ref(entry.pool_), [](auto& pool) noexcept {
            pool.close_now();
        });
    }
}

task<void> detail::db_registry::join_after_operations() & {
    for (auto& entry : entries_) {
        co_await visit_db_pool(db_client_runtime::pool_ref(entry.pool_), [](auto& pool) {
            return pool.join();
        });
    }
    // Pool cleanup has handed off its committed writes; drain them before
    // closing the cache's Redis capability.
    for (auto& entry : entries_) {
        if (entry.cache_) {
            co_await entry.cache_->join();
        }
    }
#ifdef RUVIA_ENABLE_REDIS
    co_await cache_scope_.close_and_join();
#endif
}

db_executor detail::db_registry::get(const const_worker_services& services, std::optional<std::string_view> alias) const {
    auto executor = get(services.capability_scope(), services.io_metrics(), alias);
    executor.options_.timeout_ = services.handler_deadline().timeout();
    executor.request_stop_ = services.stop_token();
    return executor;
}

db_executor detail::db_registry::get(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, std::optional<std::string_view> alias) const {
    const auto index = alias_index_.find(alias.value_or(default_capability_alias));
    if (!index) {
        throw db_error(backend_error_code::not_configured, std::nullopt, alias ? "database is not configured" : "default database is not configured");
    }
    const auto& entry = entries_[*index];
    return db_executor(db_client_runtime::pool_ref(entry.pool_), scope, io_metrics, entry.cache_.get(), db_client_runtime::pool_config(entry.pool_).statement_policy_);
}

}  // namespace ruvia
