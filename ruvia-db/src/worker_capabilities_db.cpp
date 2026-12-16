#ifdef RUVIA_ENABLE_DATABASE

#include <algorithm>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend_capability.h"
#include "db_config_storage.h"
#include "db_registry.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_executor.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_services.h"

namespace ruvia::detail {

class redis_registry;

namespace {

constexpr int db_capability_start_order = 20;

void* create_db_registry(const event_loop_ref& loop, const void* app_config, worker_capability_extension::peer_lookup_type lookup_peer, void* lookup_context) {
    const auto* const definitions = static_cast<const std::vector<db_definition>*>(app_config);
    if (definitions == nullptr || definitions->empty()) {
        return nullptr;
    }
    const bool needs_redis = std::ranges::any_of(*definitions, [](const db_definition& definition) {
        return definition.query_cache_ && !definition.query_cache_->store_;
    });
    void* const redis_raw = needs_redis && lookup_peer != nullptr ? lookup_peer(lookup_context, type_key<redis_registry>()) : nullptr;
    return std::make_unique<db_registry>(asio_context(loop), loop.worker(), std::span<const db_definition>(*definitions), static_cast<redis_registry*>(redis_raw)).release();
}

template <typename host_type>
host_type& register_db_capability(host_type& host, db_registration_config config, const char* running_message) {
    host.require_stopped(running_message);
    validate_capability_alias(config.alias_.view(), "database alias must not be empty");
    db_definition replacement{std::string(config.alias_.view()), db_config_storage(config.config_)};
    if (config.query_cache_) {
#ifndef RUVIA_ENABLE_REDIS
        if (!config.query_cache_->store_) {
            throw std::invalid_argument("database query cache requires Redis support or a custom cache store");
        }
#endif
        replacement.query_cache_.emplace(*config.query_cache_);
    }
    return register_capability_definition(host,
        worker_capability_extension{
            .key_ = type_key<db_registry>(),
            .start_order_ = db_capability_start_order,
            .create_ = &create_db_registry,
            .ops_ = backend_capability_ops<db_registry, &db_registry::join_after_operations>(),
        },
        std::move(replacement), running_message);
}

db_executor resolve_db(const const_worker_services& services, std::optional<std::string_view> alias) {
    const auto clients = services.client_registries();
    if (clients.has_borrowed()) {
        if (const auto* client = static_cast<const db_client*>(clients.borrowed_extension(type_key<db_client>(), alias.value_or(default_capability_alias)))) {
            return db_executor_access::make_scoped(*client, services.capability_scope(), services.io_metrics(), services.stop_token());
        }
    }
    const auto* databases = static_cast<const db_registry*>(clients.capability_registry(type_key<db_registry>()));
    if (databases == nullptr) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
    }
    return databases->get(services.capability_scope(), services.io_metrics(), services.stop_token(), alias);
}

}  // namespace

db_executor db_from_services(const_worker_services services) {
    return resolve_db(services, std::nullopt);
}

db_executor db_from_services(const_worker_services services, std::string_view alias) {
    return resolve_db(services, alias);
}

}  // namespace ruvia::detail

namespace ruvia {

void db_installer::operator()(application& app) && {
    if (!config_.has_value()) {
        clear_capability_extension(app, type_key<detail::db_registry>(), "cannot configure database while app is running");
        return;
    }
    detail::register_db_capability(app, std::move(*config_), "cannot configure database while app is running");
}

void db_installer::operator()(test_app& app) && {
    if (!config_.has_value()) {
        clear_capability_extension(app, type_key<detail::db_registry>(), "cannot configure database after test_app first dispatch()");
        return;
    }
    detail::register_db_capability(app, std::move(*config_), "cannot configure database after test_app first dispatch()");
}

void borrowed_db_installer::operator()(router& target) && {
    target.bind_client_extension(client_->worker(), alias_.view(), *client_);
}

void borrowed_db_installer::operator()(test_app& target) && {
    target.bind_client_extension(client_->worker(), alias_.view(), *client_);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
