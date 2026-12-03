#ifdef RUVIA_ENABLE_REDIS

#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "redis_pool.h"
#include "ruvia/app.h"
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

void* create_redis_registry(asio::io_context& io_context, const worker_ref& worker_value, const void* app_config, worker_capability_extension::peer_lookup_type, void*) {
    const auto* const definitions = static_cast<const std::vector<redis_definition_type>*>(app_config);
    if (definitions == nullptr || definitions->empty()) {
        return nullptr;
    }
    return new redis_registry(io_context, std::span<const redis_definition_type>(*definitions), worker_value);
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

[[nodiscard]] worker_capability_extension* find_redis_extension(std::vector<worker_capability_extension>& extensions) noexcept {
    const void* const key = redis_capability_key();
    for (auto& ext : extensions) {
        if (ext.key_ == key) {
            return &ext;
        }
    }
    return nullptr;
}

template <typename host_type>
host_type& register_redis_capability(host_type& host, redis_registration_config config, const char* running_message) {
    host.require_stopped(running_message);
    validate_capability_alias(config.alias_.view(), "redis alias must not be empty");
    redis_definition_type replacement{std::string(config.alias_.view()), redis_config_storage(config.config_)};
    std::optional<redis_definition_type> retired;
    return host.edit_capability_extension(
        [&replacement, &retired](std::vector<worker_capability_extension>& extensions) {
        auto* const ext = find_redis_extension(extensions);
        if (ext == nullptr) {
            auto definitions = std::make_shared<std::vector<redis_definition_type>>();
            definitions->push_back(std::move(replacement));
            extensions.push_back(worker_capability_extension{
                .key_ = redis_capability_key(),
                .start_order_ = redis_capability_start_order,
                .app_config_ = std::move(definitions),
                .create_ = &create_redis_registry,
                .ops_ = redis_capability_ops,
            });
            return;
        }
        auto& definitions = *static_cast<std::vector<redis_definition_type>*>(ext->app_config_.get());
        upsert_named_capability_definition(definitions, std::move(replacement), retired);
    },
        running_message);
}

template <typename host_type>
host_type& clear_redis_capability(host_type& host, const char* running_message) {
    std::shared_ptr<void> retired;
    return host.edit_capability_extension(
        [&retired](std::vector<worker_capability_extension>& extensions) {
        const void* const key = redis_capability_key();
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

redis_executor redis_from_services(ruvia::worker_services services) {
    const auto clients = services.client_registries();
    auto& scope = services.get_operation_scope();
    auto* const io_metrics = services.io_metrics();
    const auto& stop = services.get_stop_token();
    if (clients.has_borrowed()) {
        return redis_from_services(services, default_capability_alias);
    }
    auto* const redis = static_cast<redis_registry*>(clients.capability_registry(redis_capability_key()));
    if (!clients.attached() || redis == nullptr) {
        throw redis_error(backend_error_code::not_configured, "redis is not configured");
    }
    return redis->get(scope, io_metrics).bind_caller_scope(scope, io_metrics, stop);
}

redis_executor redis_from_services(ruvia::worker_services services, std::string_view alias) {
    const auto clients = services.client_registries();
    auto& scope = services.get_operation_scope();
    auto* const io_metrics = services.io_metrics();
    const auto& stop = services.get_stop_token();
    if (clients.has_borrowed()) {
        const auto* const client = static_cast<const redis_client*>(clients.borrowed_extension(borrowed_redis_kind_key(), alias));
        if (client == nullptr) {
            throw redis_error(backend_error_code::not_configured, "redis is not configured");
        }
        return client->redis().bind_caller_scope(scope, io_metrics, stop);
    }
    auto* const redis = static_cast<redis_registry*>(clients.capability_registry(redis_capability_key()));
    if (!clients.attached() || redis == nullptr) {
        throw redis_error(backend_error_code::not_configured, "redis is not configured");
    }
    return redis->get(alias, scope, io_metrics).bind_caller_scope(scope, io_metrics, stop);
}

}  // namespace ruvia::detail

namespace ruvia {

application& use_redis(application& app, redis_registration_config config) {
    return detail::register_redis_capability(app, std::move(config), "cannot configure redis while app is running");
}

application& use_redis(application& app, redis_config config) {
    return use_redis(app, redis_registration_config{.config_ = std::move(config)});
}

application& use_redis(application& app, std::nullptr_t) {
    return detail::clear_redis_capability(app, "cannot configure redis while app is running");
}

test_app& use_redis(test_app& app, redis_registration_config config) {
    return detail::register_redis_capability(app, std::move(config), "cannot configure redis after test_app first dispatch()");
}

test_app& use_redis(test_app& app, redis_config config) {
    return use_redis(app, redis_registration_config{.config_ = std::move(config)});
}

test_app& use_redis(test_app& app, std::nullptr_t) {
    return detail::clear_redis_capability(app, "cannot configure redis after test_app first dispatch()");
}

router& bind_redis(router& target, std::string_view alias, const redis_client& client) {
    return target.bind_client_extension(detail::borrowed_redis_kind_key(), client.worker(), alias, &client);
}

test_app& bind_redis(test_app& target, std::string_view alias, const redis_client& client) {
    return target.bind_client_extension(detail::borrowed_redis_kind_key(), client.worker(), alias, &client);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
