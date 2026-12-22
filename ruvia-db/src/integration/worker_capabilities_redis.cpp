#ifdef RUVIA_ENABLE_REDIS

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "redis/connection/redis_registry.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/redis_executor.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_services.h"

namespace ruvia::detail {

namespace {

struct redis_registry_factory final {
    std::vector<redis_definition_type> definitions_;

    [[nodiscard]] std::unique_ptr<redis_registry> operator()(const worker_capability_context& context) const {
        return std::make_unique<redis_registry>(asio_context(context.loop_), definitions_, context.loop_.worker());
    }
};

redis_executor resolve_redis(const const_worker_services& services, std::optional<std::string_view> alias) {
    const auto clients = services.client_registries();
    if (clients.has_borrowed()) {
        if (const auto* client = clients.borrowed_extension<redis_client>(alias.value_or(default_capability_alias))) {
            return redis_executor_access::make_scoped(*client, services.capability_scope(), services.io_metrics(), services.stop_token());
        }
    }
    const auto* redis = clients.capability_registry<redis_registry>();
    if (redis == nullptr) {
        throw redis_error(backend_error_code::not_configured, "redis is not configured");
    }
    return redis_executor_access::make_scoped(redis->runtime_for(alias), services.capability_scope(), services.io_metrics(), {}, services.stop_token());
}

}  // namespace

redis_executor redis_from_services(const_worker_services services) {
    return resolve_redis(services, std::nullopt);
}

redis_executor redis_from_services(const_worker_services services, std::string_view alias) {
    return resolve_redis(services, alias);
}

}  // namespace ruvia::detail

namespace ruvia {

void redis_installer::operator()(application& app) && {
    update_worker_capabilities(app, *this);
}

void redis_installer::operator()(test_app& app) && {
    update_worker_capabilities(app, *this);
}

void redis_installer::operator()(worker_capability_catalog& catalog) const {
    if (!config_) {
        catalog.erase<detail::redis_registry>();
        return;
    }
    detail::redis_definition_type replacement{std::string(config_->alias_.view()), detail::redis_config_storage(config_->config_)};
    auto definitions = catalog.updated_definitions<detail::redis_registry, detail::redis_registry_factory>(std::move(replacement));
    catalog.provide<detail::redis_registry>(detail::redis_registry_factory{std::move(definitions)});
}

void borrowed_redis_installer::operator()(::ruvia::router& target) && {
    (void)target.bind_client_extension(client_->worker(), alias_.view(), *client_);
}

void borrowed_redis_installer::operator()(test_app& target) && {
    (void)target.bind_client_extension(client_->worker(), alias_.view(), *client_);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
