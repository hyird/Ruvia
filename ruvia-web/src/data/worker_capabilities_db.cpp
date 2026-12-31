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

#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/db_client.h"
#include "ruvia/db_installer.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_services.h"
#include "sql/execution/db_config_storage.h"
#include "sql/execution/db_registry.h"

namespace ruvia::detail {

class redis_registry;

namespace {

struct db_registry_factory final {
    std::vector<db_definition> definitions_;

    [[nodiscard]] std::unique_ptr<db_registry> operator()(const worker_capability_context& context) const {
        return std::make_unique<db_registry>(asio_context(context.loop_), context.loop_.worker(), definitions_);
    }

#ifdef RUVIA_ENABLE_REDIS
    [[nodiscard]] std::unique_ptr<db_registry> operator()(const worker_capability_context& context, redis_registry& redis) const {
        return std::make_unique<db_registry>(asio_context(context.loop_), context.loop_.worker(), definitions_, &redis);
    }
#endif
};

db_executor resolve_db(const const_worker_services& services, std::optional<std::string_view> alias) {
    const auto clients = services.client_registries();
    if (clients.has_borrowed()) {
        if (const auto* client = clients.borrowed_extension<db_client>(alias.value_or(default_capability_alias))) {
            return db_executor_access::make_scoped(*client, services);
        }
    }
    const auto* databases = clients.capability_registry<db_registry>();
    if (databases == nullptr) {
        throw db_error(backend_error_code::not_configured, std::nullopt, "database is not configured");
    }
    return databases->get(services, alias);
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
    update_worker_capabilities(app, *this);
}

void db_installer::operator()(test_app& app) && {
    update_worker_capabilities(app, *this);
}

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

namespace detail {
struct client_extension_access final {
    template <typename host_type, typename client_type>
    static void bind(host_type& target, const worker_ref& client_worker, std::string_view alias, const client_type& client) {
        (void)target.bind_erased_client_extension(type_key<client_type>(), client_worker, alias, std::addressof(client));
    }
};
}  // namespace detail

void borrowed_db_installer::operator()(router& target) && {
    detail::client_extension_access::bind(target, client_->worker(), alias_.view(), *client_);
}

void borrowed_db_installer::operator()(test_app& target) && {
    detail::client_extension_access::bind(target, client_->worker(), alias_.view(), *client_);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
