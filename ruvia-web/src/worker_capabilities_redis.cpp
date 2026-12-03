#include "worker_capabilities.h"

#ifdef RUVIA_ENABLE_REDIS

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
#include "redis_executor.h"
#include "redis_pool.h"
#include "request_stream.h"
#include "startup_config.h"
#include "stop_token.h"
#include "task.h"
#include "web_worker.h"
#include "worker_ref.h"
#include "worker_services.h"

namespace ruvia::detail {

namespace {

void* create_redis_registry(asio::io_context& io_context, std::span<const redis_definition_type> redis, const worker_ref& worker_value) {
    return new redis_registry(io_context, redis, worker_value);
}

void destroy_redis_registry(void* instance) noexcept {
    delete static_cast<redis_registry*>(instance);
}

bool redis_registry_empty(const void* instance) noexcept {
    return static_cast<const redis_registry*>(instance)->empty();
}

task<void> redis_registry_connect(void* instance) {
    return static_cast<redis_registry*>(instance)->connect();
}

void redis_registry_close_now(void* instance) noexcept {
    static_cast<redis_registry*>(instance)->close_now();
}

constexpr redis_capability_backend redis_backend{
    .create_ = &create_redis_registry,
    .ops_ = {
        .destroy_ = &destroy_redis_registry,
        .empty_ = &redis_registry_empty,
        .connect_ = &redis_registry_connect,
        .close_now_ = &redis_registry_close_now,
    },
};

}  // namespace

void borrowed_clients::bind_redis(const worker_ref& worker, std::string_view alias, const redis_client& client) {
    if (client.worker().id() != worker.id()) {
        throw std::invalid_argument("a router borrows only clients bound to its own worker");
    }
    validate_capability_alias(alias, "borrowed client alias must not be empty");
    for (const auto& entry : redis_) {
        if (std::string_view(entry.alias_) == alias) {
            throw std::invalid_argument("borrowed client alias is already bound");
        }
    }
    redis_.push_back(alias_entry<redis_client>{std::string(alias), &client});
}

const redis_client* borrowed_clients::redis(std::string_view alias) const noexcept {
    for (const auto& entry : redis_) {
        if (std::string_view(entry.alias_) == alias) {
            return entry.client_;
        }
    }
    return nullptr;
}

redis_executor worker_client_registry_view::redis(operation_scope& operation_scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) const {
    if (borrowed_ != nullptr) {
        return redis(default_capability_alias, operation_scope, io_metrics, stop_token_value);
    }
    if (!attached() || redis_ == nullptr) {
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
    if (!attached() || redis_ == nullptr) {
        throw redis_error(backend_error_code::not_configured, "redis is not configured");
    }
    return redis_->get(alias, operation_scope, io_metrics).bind_caller_scope(operation_scope, io_metrics, stop_token_value);
}

redis_executor worker_services::redis() const {
    return clients_.redis(*operation_scope_, io_metrics_, *stop_token_);
}

redis_executor worker_services::redis(std::string_view alias) const {
    return clients_.redis(alias, *operation_scope_, io_metrics_, *stop_token_);
}

}  // namespace ruvia::detail

namespace ruvia {

application& application::redis(redis_registration_config config) & {
    {
        std::lock_guard lock(state_->mutex_);
        detail::ensure_app_not_running(state_->lifecycle_.active(), "cannot configure redis while app is running");
    }
    detail::validate_capability_alias(config.alias_.view(), "redis alias must not be empty");
    detail::redis_definition_type replacement{std::string(config.alias_.view()), detail::redis_config_storage(config.config_)};
    detail::register_redis_capability_backend(detail::redis_backend);
    std::optional<detail::redis_definition_type> retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot configure redis while app is running", [&replacement, &retired](detail::app_state& state_value) {
        detail::upsert_named_capability_definition(state_value.redis_, std::move(replacement), retired);
    });
}

application& application::redis(std::nullptr_t) & {
    std::vector<detail::redis_definition_type> retired;
    return detail::mutate_stopped_app(*this, *state_, "cannot configure redis while app is running", [&retired](detail::app_state& state_value) {
        retired.swap(state_value.redis_);
    });
}

template <typename host_type>
redis_executor worker_services_access<host_type>::redis() const& {
    return services().redis();
}

template <typename host_type>
redis_executor worker_services_access<host_type>::redis(std::string_view alias) const& {
    return services().redis(alias);
}

template redis_executor worker_services_access<context>::redis() const&;
template redis_executor worker_services_access<context>::redis(std::string_view) const&;
template redis_executor worker_services_access<request_stream>::redis() const&;
template redis_executor worker_services_access<request_stream>::redis(std::string_view) const&;
template redis_executor worker_services_access<web_worker_context>::redis() const&;
template redis_executor worker_services_access<web_worker_context>::redis(std::string_view) const&;

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
