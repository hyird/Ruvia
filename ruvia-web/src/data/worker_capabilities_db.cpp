#ifdef RUVIA_ENABLE_DATABASE

#include <algorithm>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#ifdef RUVIA_ENABLE_REDIS
#include "redis/connection/redis_registry.h"
#endif
#include "ruvia/asio_bridge.h"
#include "ruvia/db_client.h"
#include "ruvia/db_installer.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_registry.h"

namespace ruvia::detail {

namespace {

struct db_registry_factory final {
    std::vector<db_definition> definitions_;
    named_capability_index aliases_{definitions_};

    [[nodiscard]] std::unique_ptr<db_registry> operator()(const worker_capability_context& context) const {
        return std::make_unique<db_registry>(asio_context(context.worker_), context.worker_, definitions_, aliases_);
    }

#ifdef RUVIA_ENABLE_REDIS
    void validate_dependencies(const worker_capability_catalog& catalog) const {
        const auto* redis = catalog.factory<redis_registry, redis_registry_factory>();
        for (const auto& definition : definitions_) {
            if (const auto* alias = definition.query_cache_ ? std::get_if<std::string>(&definition.query_cache_->backend_) : nullptr) {
                if (!redis || !redis->aliases_.find(*alias)) {
                    throw std::invalid_argument("database query cache requires a registered Redis alias: " + *alias);
                }
            }
        }
    }

    [[nodiscard]] std::unique_ptr<db_registry> operator()(const worker_capability_context& context, redis_registry& redis) const {
        return std::make_unique<db_registry>(asio_context(context.worker_), context.worker_, definitions_, aliases_, &redis);
    }
#endif
};

}  // namespace

db_executor db_from_services(const const_worker_services& services, std::optional<std::string_view> alias) {
    const auto clients = services.client_registries();
    if (const auto* client = clients.borrowed_extension<db_client>(alias.value_or(default_capability_alias))) {
        return db_executor_access::make_scoped(*client, services);
    }
    const auto* databases = clients.capability_registry<db_registry>();
    if (databases == nullptr) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
    }
    return databases->get(services, alias);
}

const worker_ref& db_client_worker(const db_client& client) noexcept {
    return client.worker();
}
}  // namespace ruvia::detail

namespace ruvia {

void db_installer::operator()(worker_capability_catalog& catalog) const {
    if (!config_) {
        catalog.erase<detail::db_registry>();
        return;
    }
    detail::db_definition replacement{std::string(config_->alias_.view()), detail::db_config_storage(config_->config_)};
    if (config_->query_cache_) {
        replacement.query_cache_.emplace(*config_->query_cache_);
    }
    detail::db_registry_factory factory{catalog.updated_definitions<detail::db_registry, detail::db_registry_factory>(std::move(replacement))};
#ifdef RUVIA_ENABLE_REDIS
    // Replacing the last Redis-backed alias with a custom store removes the
    // dependency as well. Registration order never determines cache lifetime.
    if (std::ranges::any_of(factory.definitions_, [](const detail::db_definition& definition) {
        return definition.query_cache_ && std::holds_alternative<std::string>(definition.query_cache_->backend_);
    })) {
        catalog.provide<detail::db_registry, detail::redis_registry>(std::move(factory));
        return;
    }
#endif
    catalog.provide<detail::db_registry>(std::move(factory));
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
