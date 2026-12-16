#ifdef RUVIA_ENABLE_REDIS

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "backend_capability.h"
#include "redis_registry.h"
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

constexpr int redis_capability_start_order = 10;

void* create_redis_registry(const event_loop_ref& loop, const void* app_config, worker_capability_extension::peer_lookup_type, void*) {
    const auto* const definitions = static_cast<const std::vector<redis_definition_type>*>(app_config);
    if (definitions == nullptr || definitions->empty()) {
        return nullptr;
    }
    return std::make_unique<redis_registry>(asio_context(loop), std::span<const redis_definition_type>(*definitions), loop.worker()).release();
}

template <typename host_type>
host_type& register_redis_capability(host_type& host, redis_registration_config config, const char* running_message) {
    host.require_stopped(running_message);
    validate_capability_alias(config.alias_.view(), "redis alias must not be empty");
    redis_definition_type replacement{std::string(config.alias_.view()), redis_config_storage(config.config_)};
    return register_capability_definition(host,
        worker_capability_extension{
            .key_ = type_key<redis_registry>(),
            .start_order_ = redis_capability_start_order,
            .create_ = &create_redis_registry,
            .ops_ = backend_capability_ops<redis_registry, &redis_registry::join>(),
        },
        std::move(replacement), running_message);
}

redis_executor resolve_redis(const const_worker_services& services, std::optional<std::string_view> alias) {
    const auto clients = services.client_registries();
    if (clients.has_borrowed()) {
        if (const auto* client = static_cast<const redis_client*>(clients.borrowed_extension(type_key<redis_client>(), alias.value_or(default_capability_alias)))) {
            return redis_executor_access::make_scoped(*client, services.capability_scope(), services.io_metrics(), services.stop_token());
        }
    }
    const auto* redis = static_cast<const redis_registry*>(clients.capability_registry(type_key<redis_registry>()));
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
    if (!config_.has_value()) {
        (void)clear_capability_extension(app, type_key<detail::redis_registry>(), "cannot configure redis while app is running");
        return;
    }
    (void)detail::register_redis_capability(app, std::move(*config_), "cannot configure redis while app is running");
}

void redis_installer::operator()(test_app& app) && {
    if (!config_.has_value()) {
        (void)clear_capability_extension(app, type_key<detail::redis_registry>(), "cannot configure redis after test_app first dispatch()");
        return;
    }
    (void)detail::register_redis_capability(app, std::move(*config_), "cannot configure redis after test_app first dispatch()");
}

void borrowed_redis_installer::operator()(::ruvia::router& target) && {
    (void)target.bind_client_extension(client_->worker(), alias_.view(), *client_);
}

void borrowed_redis_installer::operator()(test_app& target) && {
    (void)target.bind_client_extension(client_->worker(), alias_.view(), *client_);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
