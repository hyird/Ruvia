#include "worker_capabilities.h"

#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "context.h"
#include "context_access.h"
#include "env.h"
#include "http_client.h"
#include "http_client_pool.h"
#include "request_stream.h"
#include "route_table.h"
#include "startup_config.h"
#include "stop_token.h"
#include "task.h"
#include "web_worker.h"
#include "worker_ref.h"
#include "worker_state.h"
#ifdef RUVIA_ENABLE_DATABASE
#include "db_executor.h"
#include "db_pool.h"
#endif
#ifdef RUVIA_ENABLE_REDIS
#include "redis_orm.h"
#include "redis_pool.h"
#endif

namespace ruvia::detail {

namespace {

[[nodiscard]] const worker_ref& require_worker_capabilities_worker(const worker_ref& worker_value) {
    if (!worker_value.valid()) {
        throw std::invalid_argument("worker capabilities require a valid worker");
    }
    return worker_value;
}

[[nodiscard]] worker_capability_options require_worker_capability_options(worker_capability_options options) {
    if (options.connection_failure_ == nullptr) {
        throw std::invalid_argument("worker capabilities require a connection failure outlet");
    }
    return options;
}
}  // namespace

worker_capabilities::worker_capabilities(asio::io_context& io_context, const worker_ref& worker_value, worker_capability_definitions definitions, worker_capability_options options) :
    worker_(require_worker_capabilities_worker(worker_value)),
#ifdef RUVIA_ENABLE_REDIS
    redis_(io_context, definitions.redis_, worker_),
#endif
#ifdef RUVIA_ENABLE_DATABASE
    databases_(io_context, worker_, definitions.databases_
#ifdef RUVIA_ENABLE_REDIS
        ,
        &redis_
#else
        ,
        nullptr
#endif
        ),
#endif
    http_client_services_(make_http_client_worker_services(options.http_client_worker_)),
    http_clients_(io_context, worker_, definitions.http_clients_, http_client_services_),
    worker_states_(definitions.worker_states_),
    rate_limiter_(options.default_rate_limit_, options.route_rate_limits_, options.rate_limit_capacity_),
    options_(require_worker_capability_options(std::move(options))),
    worker_services_{
        .worker_ = worker_,
        .clients_ = client_registries(),
        .rate_limiter_ = &rate_limiter_,
        .env_ = options_.env_,
        .max_decoded_body_bytes_ = options_.max_decoded_body_bytes_,
        .request_target_policy_ = options_.request_target_policy_,
        .states_ = &worker_states_,
        .precompressed_static_files_ = options_.precompressed_static_files_,
        .file_io_timeout_ = options_.file_io_timeout_,
        .connection_failure_ = options_.connection_failure_,
        .trusted_proxies_ = options_.trusted_proxies_,
    } {
}

task<void> worker_capabilities::start() {
    worker_states_.initialize();
    try {
#ifdef RUVIA_ENABLE_REDIS
        if (!redis_.empty()) {
            co_await redis_.connect();
        }
#endif
#ifdef RUVIA_ENABLE_DATABASE
        if (!databases_.empty()) {
            co_await databases_.connect();
        }
#endif
    } catch (...) {
        close_now();
        worker_states_.shutdown();
        throw;
    }
    co_return;
}

void worker_capabilities::close_now() noexcept {
    http_clients_.close_now();
#ifdef RUVIA_ENABLE_DATABASE
    databases_.close_now();
#endif
#ifdef RUVIA_ENABLE_REDIS
    redis_.close_now();
#endif
}

task<void> worker_capabilities::stop() {
    close_now();
    std::exception_ptr failure;
    try {
        co_await http_clients_.join();
    } catch (...) {
        failure = std::current_exception();
    }
    worker_states_.shutdown();
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

context_services worker_capabilities::make_context_services(const stop_token& stop_token_value) {
    return context_services(worker_services_, stop_token_value);
}

worker_client_registry_view worker_capabilities::client_registries() noexcept {
    return worker_client_registry_view(http_clients_
#ifdef RUVIA_ENABLE_DATABASE
        ,
        databases_
#endif
#ifdef RUVIA_ENABLE_REDIS
        ,
        redis_
#endif
    );
}

const worker_state_registry& worker_capabilities::worker_states() const noexcept {
    return worker_states_;
}

namespace {

void require_borrowed_client_worker(const worker_ref& router_worker, const worker_ref& client_worker) {
    if (client_worker.id() != router_worker.id()) {
        throw std::invalid_argument("a router borrows only clients bound to its own worker");
    }
}

template <typename entry_type, typename client_type>
void bind_borrowed_alias(std::vector<entry_type>& entries, std::string_view alias, const client_type& client) {
    validate_capability_alias(alias, "borrowed client alias must not be empty");
    for (const auto& entry : entries) {
        if (std::string_view(entry.alias_) == alias) {
            throw std::invalid_argument("borrowed client alias is already bound");
        }
    }
    entries.push_back(entry_type{std::string(alias), &client});
}

template <typename entry_type>
[[nodiscard]] auto find_borrowed_alias(const std::vector<entry_type>& entries, std::string_view alias) noexcept -> decltype(entries.front().client_) {
    for (const auto& entry : entries) {
        if (std::string_view(entry.alias_) == alias) {
            return entry.client_;
        }
    }
    return nullptr;
}

}  // namespace

borrowed_clients::borrowed_clients() = default;
bool borrowed_clients::empty() const noexcept {
    return http_clients_.empty()
#ifdef RUVIA_ENABLE_DATABASE
        && databases_.empty()
#endif
#ifdef RUVIA_ENABLE_REDIS
        && redis_.empty()
#endif
        ;
}

void borrowed_clients::bind_http_client(const worker_ref& worker, std::string_view alias, const http_client& client) {
    require_borrowed_client_worker(worker, client.worker());
    bind_borrowed_alias(http_clients_, alias, client);
}

const http_client* borrowed_clients::http_clients(std::string_view alias) const noexcept {
    return find_borrowed_alias(http_clients_, alias);
}

#ifdef RUVIA_ENABLE_DATABASE
void borrowed_clients::bind_db(const worker_ref& worker, std::string_view alias, const db_client& client) {
    require_borrowed_client_worker(worker, client.worker());
    bind_borrowed_alias(databases_, alias, client);
}

const db_client* borrowed_clients::db(std::string_view alias) const noexcept {
    return find_borrowed_alias(databases_, alias);
}
#endif

#ifdef RUVIA_ENABLE_REDIS
void borrowed_clients::bind_redis(const worker_ref& worker, std::string_view alias, const redis_client& client) {
    require_borrowed_client_worker(worker, client.worker());
    bind_borrowed_alias(redis_, alias, client);
}

const redis_client* borrowed_clients::redis(std::string_view alias) const noexcept {
    return find_borrowed_alias(redis_, alias);
}
#endif

#ifdef RUVIA_ENABLE_DATABASE
db_executor worker_client_registry_view::db(operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        return db(default_capability_alias, operation_scope, io_metrics, stop_token_value);
    }
    if (!attached()) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
    }
    return databases_->get(operation_scope, io_metrics).bind_caller_scope(operation_scope, io_metrics, stop_token_value);
}

db_executor worker_client_registry_view::db(std::string_view alias, operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        const auto* client = borrowed_->db(alias);
        if (client == nullptr) {
            throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
        }
        return client->db().bind_caller_scope(operation_scope, io_metrics, stop_token_value);
    }
    if (!attached()) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
    }
    return databases_->get(alias, operation_scope, io_metrics).bind_caller_scope(operation_scope, io_metrics, stop_token_value);
}
#endif

#ifdef RUVIA_ENABLE_REDIS
redis_executor worker_client_registry_view::redis(operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        return redis(default_capability_alias, operation_scope, io_metrics, stop_token_value);
    }
    if (!attached()) {
        throw redis_error(backend_error_code::not_configured, "redis is not configured");
    }
    return redis_->get(operation_scope, io_metrics).bind_caller_scope(operation_scope, io_metrics, stop_token_value);
}

redis_executor worker_client_registry_view::redis(std::string_view alias, operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        const auto* client = borrowed_->redis(alias);
        if (client == nullptr) {
            throw redis_error(backend_error_code::not_configured, "redis is not configured");
        }
        return client->redis().bind_caller_scope(operation_scope, io_metrics, stop_token_value);
    }
    if (!attached()) {
        throw redis_error(backend_error_code::not_configured, "redis is not configured");
    }
    return redis_->get(alias, operation_scope, io_metrics).bind_caller_scope(operation_scope, io_metrics, stop_token_value);
}
#endif

http_client_ref worker_client_registry_view::http_client(operation_scope& operation_scope, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        return http_client(default_capability_alias, operation_scope, stop_token_value);
    }
    if (!attached()) {
        throw http_client_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
    }
    return http_clients_->get(operation_scope, stop_token_value);
}

http_client_ref worker_client_registry_view::http_client(std::string_view alias, operation_scope& operation_scope, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        return borrowed_http_clients(alias).ref().bind_caller_scope(operation_scope, stop_token_value);
    }
    if (!attached()) {
        throw http_client_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
    }
    return http_clients_->get(alias, operation_scope, stop_token_value);
}
const http_client& worker_client_registry_view::borrowed_http_clients(std::string_view alias) const {
    const auto* clients = borrowed_->http_clients(alias);
    if (clients == nullptr) {
        throw http_client_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
    }
    return *clients;
}

void* worker_services::worker_state_instance(const void* type_key) const {
    auto* instance = worker_states_ == nullptr ? nullptr : worker_states_->instance(type_key);
    if (instance == nullptr) {
        throw std::logic_error("worker state type is not registered: call application::use_worker_state<state_type>() or router::bind_worker_state()");
    }
    return instance;
}

const ruvia::env& worker_services::env() const noexcept {
    static const ruvia::env empty;
    return env_ != nullptr ? *env_ : empty;
}

http_client_ref worker_services::http_client() const {
    return clients_.http_client(*operation_scope_, *stop_token_);
}

http_client_ref worker_services::http_client(std::string_view alias) const {
    return clients_.http_client(alias, *operation_scope_, *stop_token_);
}

#ifdef RUVIA_ENABLE_DATABASE
db_executor worker_services::db() const {
    return clients_.db(*operation_scope_, io_metrics_, *stop_token_);
}

db_executor worker_services::db(std::string_view alias) const {
    return clients_.db(alias, *operation_scope_, io_metrics_, *stop_token_);
}
#endif

#ifdef RUVIA_ENABLE_REDIS
redis_executor worker_services::redis() const {
    return clients_.redis(*operation_scope_, io_metrics_, *stop_token_);
}

redis_executor worker_services::redis(std::string_view alias) const {
    return clients_.redis(alias, *operation_scope_, io_metrics_, *stop_token_);
}
#endif

}  // namespace ruvia::detail

namespace ruvia {

template <typename host_type>
http_client_ref worker_services_access<host_type>::http_client() const& {
    return services().http_client();
}

template <typename host_type>
http_client_ref worker_services_access<host_type>::http_client(std::string_view alias) const& {
    return services().http_client(alias);
}

#ifdef RUVIA_ENABLE_DATABASE
template <typename host_type>
db_executor worker_services_access<host_type>::db() const& {
    return services().db();
}

template <typename host_type>
db_executor worker_services_access<host_type>::db(std::string_view alias) const& {
    return services().db(alias);
}
#endif

#ifdef RUVIA_ENABLE_REDIS
template <typename host_type>
redis_executor worker_services_access<host_type>::redis() const& {
    return services().redis();
}

template <typename host_type>
redis_executor worker_services_access<host_type>::redis(std::string_view alias) const& {
    return services().redis(alias);
}
#endif

template class worker_services_access<context>;
template class worker_services_access<request_stream>;
template class worker_services_access<web_worker_context>;

}  // namespace ruvia
