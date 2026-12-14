#ifdef RUVIA_ENABLE_REDIS

#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "redis_pool.h"
#include "ruvia/app.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/event_loop.h"
#include "ruvia/redis_executor.h"
#include "ruvia/router.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"

namespace ruvia::detail {

namespace {

constexpr int redis_capability_start_order = 10;

[[nodiscard]] const void* redis_capability_key() noexcept {
    return type_key<redis_registry>();
}

[[nodiscard]] const void* borrowed_redis_kind_key() noexcept {
    return type_key<redis_client>();
}

void* create_redis_registry(const event_loop& loop, const void* app_config, worker_capability_extension::peer_lookup_type, void*) {
    const auto* const definitions = static_cast<const std::vector<redis_definition_type>*>(app_config);
    if (definitions == nullptr || definitions->empty()) {
        return nullptr;
    }
    return std::make_unique<redis_registry>(asio_context(loop), std::span<const redis_definition_type>(*definitions), loop.worker()).release();
}

void destroy_redis_registry(void* instance) noexcept {
    std::default_delete<redis_registry>{}(static_cast<redis_registry*>(instance));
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

task<void> redis_registry_join(void* instance) {
    return static_cast<redis_registry*>(instance)->join();
}

constexpr erased_capability_ops redis_capability_ops{
    .destroy_ = &destroy_redis_registry,
    .empty_ = &redis_registry_empty,
    .connect_ = &redis_registry_connect,
    .close_now_ = &redis_registry_close_now,
    .join_ = &redis_registry_join,
};

template <typename host_type>
host_type& register_redis_capability(host_type& host, redis_registration_config config, const char* running_message) {
    host.require_stopped(running_message);
    validate_capability_alias(config.alias_.view(), "redis alias must not be empty");
    redis_definition_type replacement{std::string(config.alias_.view()), redis_config_storage(config.config_)};
    return register_capability_definition(host,
        worker_capability_extension{
            .key_ = redis_capability_key(),
            .start_order_ = redis_capability_start_order,
            .create_ = &create_redis_registry,
            .ops_ = redis_capability_ops,
        },
        std::move(replacement), running_message);
}

}  // namespace

redis_executor redis_from_services(ruvia::const_worker_services services) {
    const auto clients = services.client_registries();
    auto& scope = services.operation_scope();
    auto* const io_metrics = services.io_metrics();
    const auto& stop = services.stop_token();
    if (clients.has_borrowed()) {
        if (const auto* const client = static_cast<const redis_client*>(clients.borrowed_extension(borrowed_redis_kind_key(), default_capability_alias))) {
            return redis_executor_access::make_scoped(*client, scope, io_metrics, stop);
        }
    }
    auto* const redis = static_cast<redis_registry*>(clients.capability_registry(redis_capability_key()));
    if (!clients.attached() || redis == nullptr) {
        throw redis_error(backend_error_code::not_configured, "redis is not configured");
    }
    return redis_executor_access::make_scoped(*redis, scope, io_metrics, stop);
}

redis_executor redis_from_services(ruvia::const_worker_services services, std::string_view alias) {
    const auto clients = services.client_registries();
    auto& scope = services.operation_scope();
    auto* const io_metrics = services.io_metrics();
    const auto& stop = services.stop_token();
    if (clients.has_borrowed()) {
        if (const auto* const client = static_cast<const redis_client*>(clients.borrowed_extension(borrowed_redis_kind_key(), alias))) {
            return redis_executor_access::make_scoped(*client, scope, io_metrics, stop);
        }
    }
    auto* const redis = static_cast<redis_registry*>(clients.capability_registry(redis_capability_key()));
    if (!clients.attached() || redis == nullptr) {
        throw redis_error(backend_error_code::not_configured, "redis is not configured");
    }
    return redis_executor_access::make_scoped(*redis, alias, scope, io_metrics, stop);
}

}  // namespace ruvia::detail

namespace ruvia {

void redis_installer::operator()(application& app) && {
    if (!config_.has_value()) {
        (void)clear_capability_extension(app, detail::redis_capability_key(), "cannot configure redis while app is running");
        return;
    }
    (void)detail::register_redis_capability(app, std::move(*config_), "cannot configure redis while app is running");
}

void redis_installer::operator()(test_app& app) && {
    if (!config_.has_value()) {
        (void)clear_capability_extension(app, detail::redis_capability_key(), "cannot configure redis after test_app first dispatch()");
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
