#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "config_validation.h"
#include "db_config_storage.h"
#include "db_pool.h"
#include "db_query_cache.h"
#include "db_registry.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/client_lifecycle.h"
#include "ruvia/db_executor.h"
#include "ruvia/dns_resolver.h"
#include "ruvia/event_loop.h"
#include "ruvia/task_scope.h"
#include "ruvia/worker_capability.h"
#ifdef RUVIA_ENABLE_REDIS
#include "redis_pool.h"
#include "ruvia/redis_executor.h"
#endif

namespace ruvia::detail {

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

class db_client_state final : public std::enable_shared_from_this<db_client_state> {
public:
    db_client_state(event_loop loop, const db_config& config);
    db_client_state(event_loop loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy);
#ifdef RUVIA_ENABLE_REDIS
    db_client_state(event_loop loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy);
#endif

    db_client_state(const db_client_state&) = delete;
    db_client_state& operator=(const db_client_state&) = delete;

    [[nodiscard]] client_lifecycle<db_client_state>& lifecycle() noexcept {
        return *lifecycle_;
    }
    void init_lifecycle() {
        lifecycle_.emplace(*this, loop_);
        if (worker_bound_cache_) {
            (void)lifecycle_->operation_scope();
        }
    }
    void request_stop() noexcept {
        if (lifecycle_) {
            lifecycle_->request_stop();
        }
    }
    [[nodiscard]] db_executor executor();
    [[nodiscard]] db_executor executor(operation_scope& scope, request_io_metrics* io_metrics, const stop_token& request_stop);

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }

private:
    friend class client_lifecycle<db_client_state>;
    static constexpr std::string_view client_name{"database"};
    [[noreturn]] static void throw_not_ready();
    [[nodiscard]] db_registry& backend() noexcept {
        return databases_;
    }

    event_loop loop_;
    worker_ref worker_;
    db_registry databases_;
    // Retires scopes before backend storage and its allocator are destroyed.
    std::optional<client_lifecycle<db_client_state>> lifecycle_;
    bool worker_bound_cache_{false};
};
db_client_state::db_client_state(event_loop loop, const db_config& config) :
    loop_(client_lifecycle<db_client_state>::require_loop(std::move(loop))),
    worker_(loop_.worker()),
    databases_(asio_context(loop_), worker_, db_config_storage(config)) {}

db_client_state::db_client_state(event_loop loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy) :
    loop_(client_lifecycle<db_client_state>::require_loop(std::move(loop))),
    worker_(loop_.worker()),
    databases_(asio_context(loop_), worker_, config, std::move(cache_store), cache_policy) {}

#ifdef RUVIA_ENABLE_REDIS
db_client_state::db_client_state(event_loop loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy) :
    loop_(client_lifecycle<db_client_state>::require_loop(std::move(loop))),
    worker_(loop_.worker()),
    databases_(asio_context(loop_), worker_, config, cache_store, cache_policy),
    worker_bound_cache_(true) {}
#endif

void db_client_state::throw_not_ready() {
    throw std::logic_error("database client is not connected");
}

db_executor db_client_state::executor() {
    lifecycle().require_ready();
    return databases_.get(lifecycle().operation_scope(), nullptr);
}

db_executor db_client_state::executor(operation_scope& scope, request_io_metrics* io_metrics, const stop_token& request_stop) {
    lifecycle().require_ready();
    return databases_.get(scope, io_metrics, request_stop);
}

db_executor db_executor_access::make_scoped(
    const db_client& client,
    ::ruvia::operation_scope& operation_scope,
    request_io_metrics* io_metrics,
    const stop_token& request_stop) {
    return client.state_->executor(operation_scope, io_metrics, request_stop);
}

}  // namespace ruvia::detail

namespace ruvia {

db_client::db_client(event_loop loop, const db_config& config) :
    state_(std::make_shared<detail::db_client_state>(std::move(loop), config)) {
    state_->init_lifecycle();
}

db_client::db_client(event_loop loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy) :
    state_(std::make_shared<detail::db_client_state>(std::move(loop), config, std::move(cache_store), cache_policy)) {
    state_->init_lifecycle();
}

#ifdef RUVIA_ENABLE_REDIS
db_client::db_client(event_loop loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy) :
    state_(std::make_shared<detail::db_client_state>(std::move(loop), config, cache_store, cache_policy)) {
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

void db_client::request_stop() noexcept {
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
namespace {

[[nodiscard]] detail::db_pool_ref_type pool_ref(const detail::db_registry::pool_owner_type& owner_value) noexcept {
    return std::visit([](const auto& value) {
        return value == nullptr ? detail::db_pool_ref_type{} : detail::db_pool_ref_type{value.get()};
    }, owner_value);
}

[[nodiscard]] const detail::db_config_storage& pool_config(const detail::db_registry::pool_owner_type& owner_value) noexcept {
    return std::visit([](const auto& value) noexcept -> const detail::db_config_storage& {
        return value->config();
    }, owner_value);
}

}  // namespace

detail::db_registry::db_registry(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config) :
    worker_(worker_value),
    entries_(),
    alias_index_()
#ifdef RUVIA_ENABLE_REDIS
    ,
    cache_scope_(worker_value)
#endif
{
    alias_index_.build({default_capability_alias});
    entries_.reserve(1);
    add(io_context, worker_value, std::move(config));
}

detail::db_registry::db_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const detail::db_definition> databases, redis_registry* redis) :
    worker_(worker_value),
    entries_(),
    alias_index_()
#ifdef RUVIA_ENABLE_REDIS
    ,
    cache_scope_(worker_value)
#endif
{
    validate_capability_aliases(databases, "database alias must not be empty", "duplicate database alias");
    alias_index_.build(databases);
    entries_.reserve(databases.size());
    for (const auto& definition : databases) {
        add(io_context, worker_value, definition.config_);
        if (definition.query_cache_) {
            if (definition.query_cache_->store_) {
                attach_cache(entries_.size() - 1, worker_value, definition.query_cache_->store_, definition.query_cache_->policy_, definition.config_, definition.alias_);
            } else {
#ifdef RUVIA_ENABLE_REDIS
                if (redis == nullptr) {
                    throw std::invalid_argument("database query cache requires an existing Redis registry");
                }
                const auto& cache = *definition.query_cache_;
                entries_.back().pending_cache_.emplace(pending_redis_cache{
                    .runtime_ = redis->runtime_for(cache.redis_alias_),
                    .policy_ = cache.policy_,
                    .prefix_ = db_cache_prefix(cache.policy_.key_prefix_, definition.alias_, definition.config_),
                });
#else
                (void)redis;
                throw std::invalid_argument("database query cache requires Redis support or a custom cache store");
#endif
            }
        }
    }
}

detail::db_registry::db_registry(asio::io_context& io_context, const worker_ref& worker_value, const db_config& config, std::shared_ptr<db_query_cache_store> store, const db_cache_config& policy) :
    db_registry(io_context, worker_value, db_config_storage(config)) {
    attach_cache(0, worker_value, std::move(store), db_cache_config_storage(policy), pool_config(entries_[0].pool_), default_capability_alias);
}

void detail::db_registry::attach_cache(std::size_t index, const worker_ref& worker_value, std::shared_ptr<db_query_cache_store> store, const db_cache_config_storage& policy, const db_config_storage& config, std::string_view alias) {
    if (!store) {
        throw std::invalid_argument("database query cache store must not be null");
    }
    auto prefix = db_cache_prefix(policy.key_prefix_, alias, config);
    entries_[index].cache_ = std::make_unique<db_query_cache_state>(worker_value, std::move(store), policy, std::move(prefix));
}

#ifdef RUVIA_ENABLE_REDIS
detail::db_registry::db_registry(asio::io_context& io_context, const worker_ref& worker_value, const db_config& config, const redis_executor& redis, const db_cache_config& policy) :
    db_registry(io_context, worker_value, db_config_storage(config)) {
    attach_cache(0, worker_value, redis, db_cache_config_storage(policy), pool_config(entries_[0].pool_), default_capability_alias);
}

void detail::db_registry::attach_cache(std::size_t index, const worker_ref& worker_value, const redis_executor& redis, const db_cache_config_storage& policy, const db_config_storage& config, std::string_view alias) {
    if (redis.worker().id() != worker_value.id()) {
        throw std::invalid_argument("database query cache Redis capability must belong to the same worker");
    }
    auto prefix = db_cache_prefix(policy.key_prefix_, alias, config);
    entries_[index].cache_ = std::make_unique<db_query_cache_state>(worker_value, redis, policy, std::move(prefix));
}
#endif

detail::db_registry::~db_registry() = default;

detail::db_registry::entry_type::entry_type(pool_owner_type pool) noexcept :
    pool_(std::move(pool)) {}

void detail::db_registry::add(asio::io_context& io_context, const worker_ref& worker_value, db_config_storage config) {
    require_client_host_lookup(config.host_, worker_value);
    pool_owner_type owner;
    switch (config.driver_) {
        case db_driver::unspecified:
            std::terminate();
        case db_driver::mariadb:
#ifdef RUVIA_ENABLE_MARIADB
            owner = std::make_unique<db_pool<mariadb_driver>>(io_context, worker_value, std::move(config));
            break;
#else
            std::terminate();
#endif
        case db_driver::postgresql:
#ifdef RUVIA_ENABLE_POSTGRESQL
            owner = std::make_unique<db_pool<postgresql_driver>>(io_context, worker_value, std::move(config));
            break;
#else
            std::terminate();
#endif
    }

    entries_.emplace_back(std::move(owner));
}

task<void> detail::db_registry::connect(operation_options options) {
    const operation_deadline deadline(options.timeout_);
    options.timeout_ = deadline.timeout();
#ifdef RUVIA_ENABLE_REDIS
    // Hosts can construct registries before the worker starts. Register the
    // borrowed Redis executor only once its cache scope is on that worker.
    for (auto& entry : entries_) {
        if (entry.pending_cache_) {
            auto& pending = *entry.pending_cache_;
            pending.runtime_.general().retain_dns_during_shutdown();
            const auto executor = pending.runtime_.executor(cache_scope_, nullptr);
            entry.cache_ = std::make_unique<db_query_cache_state>(pending.runtime_.worker(),
                executor, pending.policy_, std::move(pending.prefix_));
            entry.pending_cache_.reset();
        }
    }
#endif
    if (entries_.empty()) {
        co_return;
    }
    if (entries_.size() == 1U) {
        co_await visit_db_pool(pool_ref(entries_[0].pool_), [&](auto& pool) {
            return pool.connect(options);
        });
        co_return;
    }
    task_scope connect_scope(worker_);
    const linked_operation_options linked(options, connect_scope.token());
    std::exception_ptr first_failure;
    const auto connect_one = [](db_pool_ref_type pool_value, const operation_options& shared_options, task_scope& scope, std::exception_ptr& recorded_failure) -> task<void> {
        try {
            co_await visit_db_pool(pool_value, [&](auto& pool) {
                return pool.connect(shared_options);
            });
        } catch (...) {
            if (!recorded_failure) {
                recorded_failure = std::current_exception();
                scope.request_stop();
            }
        }
    };
    try {
        for (auto& entry : entries_) {
            connect_scope.spawn(connect_one(pool_ref(entry.pool_), linked.options(), connect_scope, first_failure));
        }
    } catch (...) {
        if (!first_failure) {
            first_failure = std::current_exception();
        }
        connect_scope.request_stop();
    }
    co_await connect_scope.join();
    if (first_failure) {
        std::rethrow_exception(first_failure);
    }
}

void detail::db_registry::close_now() noexcept {
    for (auto& entry : entries_) {
        if (entry.cache_) {
            entry.cache_->close_now();
        }
        visit_db_pool<db_pool_missing::ignore>(pool_ref(entry.pool_), [](auto& pool) noexcept {
            pool.close_now();
        });
    }
}

task<void> detail::db_registry::join_after_operations() & {
    for (auto& entry : entries_) {
        co_await visit_db_pool(pool_ref(entry.pool_), [](auto& pool) {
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

db_executor detail::db_registry::executor(const entry_type& entry, ::ruvia::operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& request_stop) const {
    return detail::db_executor_access::make_scoped(
        pool_ref(entry.pool_),
        operation_scope,
        io_metrics,
        entry.cache_.get(),
        pool_config(entry.pool_).statement_policy_,
        request_stop);
}

bool detail::db_registry::empty() const noexcept {
    return entries_.empty();
}

db_executor detail::db_registry::get(::ruvia::operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& request_stop) const {
    const auto default_pool_index = alias_index_.default_index();
    if (!default_pool_index.has_value()) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "default database is not configured");
    }
    return executor(entries_[*default_pool_index], operation_scope, io_metrics, request_stop);
}

db_executor detail::db_registry::get(std::string_view alias, ::ruvia::operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& request_stop) const {
    const auto match = alias_index_.find(alias);
    if (match.has_value()) {
        return executor(entries_[*match], operation_scope, io_metrics, request_stop);
    }
    throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
}

}  // namespace ruvia
