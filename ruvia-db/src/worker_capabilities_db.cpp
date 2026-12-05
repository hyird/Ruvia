#ifdef RUVIA_ENABLE_DATABASE

#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "db_config_storage.h"
#include "db_registry.h"
#include "ruvia/app.h"
#include "ruvia/db_executor.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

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

#ifdef RUVIA_ENABLE_REDIS
task<void> db_registry_join(void* instance) {
    co_await static_cast<db_registry*>(instance)->join();
}
#endif

constexpr erased_capability_ops db_capability_ops{
    .destroy_ = &destroy_db_registry,
    .empty_ = &db_registry_empty,
    .connect_ = &db_registry_connect,
    .close_now_ = &db_registry_close_now,
#ifdef RUVIA_ENABLE_REDIS
    .join_ = &db_registry_join,
#endif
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
    std::optional<db_definition> retired;
    return host.edit_capability_extension(
        [&replacement, &retired](std::vector<worker_capability_extension>& extensions) {
        auto* const ext = find_db_extension(extensions);
        if (ext == nullptr) {
            auto definitions = std::make_shared<std::vector<db_definition>>();
            definitions->push_back(std::move(replacement));
            extensions.push_back(worker_capability_extension{
                .key_ = db_capability_key(),
                .start_order_ = db_capability_start_order,
                .app_config_ = std::move(definitions),
                .create_ = &create_db_registry,
                .ops_ = db_capability_ops,
            });
            return;
        }
        auto& definitions = *static_cast<std::vector<db_definition>*>(ext->app_config_.get());
        upsert_named_capability_definition(definitions, std::move(replacement), retired);
    },
        running_message);
}

template <typename host_type>
host_type& clear_db_capability(host_type& host, const char* running_message) {
    std::shared_ptr<void> retired;
    return host.edit_capability_extension(
        [&retired](std::vector<worker_capability_extension>& extensions) {
        const void* const key = db_capability_key();
        for (auto it = extensions.begin(); it != extensions.end(); ++it) {
            if (it->key_ == key) {
                retired = std::move(it->app_config_);
                extensions.erase(it);
                break;
            }
        }
    },
        running_message);
}

}  // namespace

db_executor db_from_services(ruvia::worker_services services) {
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

db_executor db_from_services(ruvia::worker_services services, std::string_view alias) {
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
    return detail::register_db_capability(app, std::move(config), "cannot configure database while app is running");
}

application& use_db(application& app, db_config config) {
    return use_db(app, db_registration_config{.config_ = std::move(config)});
}

application& use_db(application& app, std::nullptr_t) {
    return detail::clear_db_capability(app, "cannot configure database while app is running");
}

test_app& use_db(test_app& app, db_registration_config config) {
    return detail::register_db_capability(app, std::move(config), "cannot configure database after test_app first dispatch()");
}

test_app& use_db(test_app& app, db_config config) {
    return use_db(app, db_registration_config{.config_ = std::move(config)});
}

test_app& use_db(test_app& app, std::nullptr_t) {
    return detail::clear_db_capability(app, "cannot configure database after test_app first dispatch()");
}

router& bind_db(router& target, std::string_view alias, const db_client& client) {
    return target.bind_client_extension(detail::borrowed_db_kind_key(), client.worker(), alias, &client);
}

test_app& bind_db(test_app& target, std::string_view alias, const db_client& client) {
    return target.bind_client_extension(detail::borrowed_db_kind_key(), client.worker(), alias, &client);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
