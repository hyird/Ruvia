#include "worker_capabilities.h"

#ifdef RUVIA_ENABLE_DATABASE

#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "app_state.h"
#include "db_config_storage.h"
#include "db_registry.h"
#include "ruvia/app.h"
#include "ruvia/db_executor.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"
#include "startup_config.h"

namespace ruvia::detail {

class redis_registry;

namespace {

constexpr int db_capability_start_order = 20;

[[nodiscard]] const void* db_capability_key() noexcept {
    return type_key<db_registry>();
}

[[nodiscard]] const void* borrowed_db_kind_key() noexcept {
    return type_key<db_client>();
}

void* create_db_registry(asio::io_context& io_context, const worker_ref& worker_value, const void* app_config, worker_capability_extension::peer_lookup_type lookup_peer, void* lookup_context) {
    const auto* const definitions = static_cast<const std::vector<db_definition>*>(app_config);
    if (definitions == nullptr || definitions->empty()) {
        return nullptr;
    }
    void* const redis_raw = lookup_peer != nullptr ? lookup_peer(lookup_context, type_key<redis_registry>()) : nullptr;
    return new db_registry(io_context, worker_value, std::span<const db_definition>(*definitions), static_cast<redis_registry*>(redis_raw));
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

constexpr erased_capability_ops db_capability_ops{
    .destroy_ = &destroy_db_registry,
    .empty_ = &db_registry_empty,
    .connect_ = &db_registry_connect,
    .close_now_ = &db_registry_close_now,
};

[[nodiscard]] worker_capability_extension* find_db_extension(std::vector<worker_capability_extension>& extensions) noexcept {
    const void* const key = db_capability_key();
    for (auto& ext : extensions) {
        if (ext.key_ == key) {
            return &ext;
        }
    }
    return nullptr;
}

}  // namespace

db_executor db_from_services(worker_services services) {
    const auto clients = services.client_registries();
    auto& scope = services.get_operation_scope();
    auto* const io_metrics = services.io_metrics();
    const auto& stop = services.get_stop_token();
    if (clients.has_borrowed()) {
        return db_from_services(services, default_capability_alias);
    }
    auto* const databases = static_cast<db_registry*>(clients.capability_registry(db_capability_key()));
    if (!clients.attached() || databases == nullptr) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
    }
    return databases->get(scope, io_metrics).bind_caller_scope(scope, io_metrics, stop);
}

db_executor db_from_services(worker_services services, std::string_view alias) {
    const auto clients = services.client_registries();
    auto& scope = services.get_operation_scope();
    auto* const io_metrics = services.io_metrics();
    const auto& stop = services.get_stop_token();
    if (clients.has_borrowed()) {
        const auto* const client = static_cast<const db_client*>(clients.borrowed_extension(borrowed_db_kind_key(), alias));
        if (client == nullptr) {
            throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
        }
        return client->db().bind_caller_scope(scope, io_metrics, stop);
    }
    auto* const databases = static_cast<db_registry*>(clients.capability_registry(db_capability_key()));
    if (!clients.attached() || databases == nullptr) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
    }
    return databases->get(alias, scope, io_metrics).bind_caller_scope(scope, io_metrics, stop);
}

}  // namespace ruvia::detail

namespace ruvia {

application& use_db(application& app, db_registration_config config) {
    auto& state_value = detail::application_access::state(app);
    {
        std::lock_guard lock(state_value.mutex_);
        detail::ensure_app_not_running(state_value.lifecycle_.active(), "cannot configure database while app is running");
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
    std::optional<detail::db_definition> retired;
    return detail::mutate_stopped_app(app, state_value, "cannot configure database while app is running", [&replacement, &retired](detail::app_state& app_state_value) {
        auto* const ext = detail::find_db_extension(app_state_value.capability_extensions_);
        if (ext == nullptr) {
            auto definitions = std::make_shared<std::vector<detail::db_definition>>();
            definitions->push_back(std::move(replacement));
            app_state_value.capability_extensions_.push_back(detail::worker_capability_extension{
                .key_ = detail::db_capability_key(),
                .start_order_ = detail::db_capability_start_order,
                .app_config_ = std::move(definitions),
                .create_ = &detail::create_db_registry,
                .ops_ = detail::db_capability_ops,
            });
            return;
        }
        auto& definitions = *static_cast<std::vector<detail::db_definition>*>(ext->app_config_.get());
        detail::upsert_named_capability_definition(definitions, std::move(replacement), retired);
    });
}

application& use_db(application& app, db_config config) {
    return use_db(app, db_registration_config{.config_ = std::move(config)});
}

application& use_db(application& app, std::nullptr_t) {
    auto& state_value = detail::application_access::state(app);
    std::shared_ptr<void> retired;
    return detail::mutate_stopped_app(app, state_value, "cannot configure database while app is running", [&retired](detail::app_state& app_state_value) {
        auto& extensions = app_state_value.capability_extensions_;
        const void* const key = detail::db_capability_key();
        for (auto it = extensions.begin(); it != extensions.end(); ++it) {
            if (it->key_ == key) {
                retired = std::move(it->app_config_);
                extensions.erase(it);
                break;
            }
        }
    });
}

router& bind_db(router& target, std::string_view alias, const db_client& client) {
    detail::borrowed_client_host_access::bind(target, detail::borrowed_db_kind_key(), client.worker(), alias, &client);
    return target;
}

test_app& bind_db(test_app& target, std::string_view alias, const db_client& client) {
    detail::borrowed_client_host_access::bind(target, detail::borrowed_db_kind_key(), client.worker(), alias, &client);
    return target;
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
