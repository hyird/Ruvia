#include "worker_capabilities.h"

#ifdef RUVIA_ENABLE_DATABASE

#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "app.h"
#include "app_state.h"
#include "context.h"
#include "db_config_storage.h"
#include "db_executor.h"
#include "db_registry.h"
#include "request_stream.h"
#include "startup_config.h"
#include "stop_token.h"
#include "task.h"
#include "web_worker.h"
#include "worker_ref.h"
#include "worker_services.h"

namespace ruvia::detail {

namespace {

void* create_db_registry(asio::io_context& io_context, const worker_ref& worker_value, std::span<const db_definition> databases, redis_registry* redis) {
    return new db_registry(io_context, worker_value, databases, redis);
}

void destroy_db_registry(void* instance) noexcept {
    delete static_cast<db_registry*>(instance);
}

bool db_registry_empty(const void* instance) noexcept {
    return static_cast<const db_registry*>(instance)->empty();
}

task<void> db_registry_connect(void* instance) {
    return static_cast<db_registry*>(instance)->connect();
}

void db_registry_close_now(void* instance) noexcept {
    static_cast<db_registry*>(instance)->close_now();
}

constexpr db_capability_backend db_backend{
    .create_ = &create_db_registry,
    .ops_ = {
        .destroy_ = &destroy_db_registry,
        .empty_ = &db_registry_empty,
        .connect_ = &db_registry_connect,
        .close_now_ = &db_registry_close_now,
    },
};

}  // namespace

void borrowed_clients::bind_db(const worker_ref& worker, std::string_view alias, const db_client& client) {
    if (client.worker().id() != worker.id()) {
        throw std::invalid_argument("a router borrows only clients bound to its own worker");
    }
    validate_capability_alias(alias, "borrowed client alias must not be empty");
    for (const auto& entry : databases_) {
        if (std::string_view(entry.alias_) == alias) {
            throw std::invalid_argument("borrowed client alias is already bound");
        }
    }
    databases_.push_back(alias_entry<db_client>{std::string(alias), &client});
}

const db_client* borrowed_clients::db(std::string_view alias) const noexcept {
    for (const auto& entry : databases_) {
        if (std::string_view(entry.alias_) == alias) {
            return entry.client_;
        }
    }
    return nullptr;
}

db_executor worker_client_registry_view::db(operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        return db(default_capability_alias, operation_scope, io_metrics, stop_token_value);
    }
    if (!attached() || databases_ == nullptr) {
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
    if (!attached() || databases_ == nullptr) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
    }
    return databases_->get(alias, operation_scope, io_metrics).bind_caller_scope(operation_scope, io_metrics, stop_token_value);
}

db_executor worker_services::db() const {
    return clients_.db(*operation_scope_, io_metrics_, *stop_token_);
}

db_executor worker_services::db(std::string_view alias) const {
    return clients_.db(alias, *operation_scope_, io_metrics_, *stop_token_);
}

}  // namespace ruvia::detail

namespace ruvia {

application& application::db(db_registration_config config) & {
    {
        std::lock_guard lock(state_->mutex_);
        detail::ensure_app_not_running(state_->lifecycle_.active(), "cannot configure database while app is running");
    }
    detail::validate_capability_alias(config.alias_.view(), "database alias must not be empty");
    detail::db_definition replacement{std::string(config.alias_.view()), detail::db_config_storage(config.config_)};
    if (config.query_cache_) {
#ifndef RUVIA_ENABLE_REDIS
        if (!config.query_cache_->store_) {
            throw std::invalid_argument("database query cache requires Redis support or a custom cache store");
        }
#endif
        replacement.query_cache_.emplace(*config.query_cache_);
    }
    detail::register_db_capability_backend(detail::db_backend);
    std::optional<detail::db_definition> retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot configure database while app is running", [&replacement, &retired](detail::app_state& state_value) {
        detail::upsert_named_capability_definition(state_value.databases_, std::move(replacement), retired);
    });
}

application& application::db(std::nullptr_t) & {
    std::vector<detail::db_definition> retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot configure database while app is running", [&retired](detail::app_state& state_value) {
        retired.swap(state_value.databases_);
    });
}

template <typename host_type>
db_executor worker_services_access<host_type>::db() const& {
    return services().db();
}

template <typename host_type>
db_executor worker_services_access<host_type>::db(std::string_view alias) const& {
    return services().db(alias);
}

template db_executor worker_services_access<context>::db() const&;
template db_executor worker_services_access<context>::db(std::string_view) const&;
template db_executor worker_services_access<request_stream>::db() const&;
template db_executor worker_services_access<request_stream>::db(std::string_view) const&;
template db_executor worker_services_access<web_worker_context>::db() const&;
template db_executor worker_services_access<web_worker_context>::db(std::string_view) const&;

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
