#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "client/pool/http_client_pool.h"
#include "client/pool/http_client_registry.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_services.h"

namespace ruvia {

namespace detail {

struct http_executor_access final {
    [[nodiscard]] static http_executor bind_caller_scope(http_executor executor, capability_scope& scope, const stop_token& host_stop) noexcept {
        return std::move(executor).bind_caller_scope(scope, host_stop);
    }
};

}  // namespace detail

namespace {

struct http_registry_factory final {
    std::vector<detail::http_client_definition_type> definitions_;
    http_client_worker_config worker_config_{};

    [[nodiscard]] std::unique_ptr<detail::http_client_registry> operator()(const worker_capability_context& context) const {
        return std::make_unique<detail::http_client_registry>(asio_context(context.worker_), context.worker_, definitions_, detail::make_http_client_worker_services(worker_config_));
    }
};

[[nodiscard]] http_executor resolve_http(const const_worker_services& services, std::string_view alias) {
    const auto clients = services.client_registries();
    auto apply_deadline = [&services](http_executor executor) -> http_executor {
        if (const auto deadline = services.handler_deadline().timeout()) {
            return std::move(executor).with_options({.timeout_ = deadline});
        }
        return executor;
    };
    if (const auto* const borrowed = clients.borrowed_extension<::ruvia::http_client>(alias)) {
        return apply_deadline(detail::http_executor_access::bind_caller_scope(borrowed->executor(), services.capability_scope(), services.stop_token()));
    }
    if (auto* const registry = clients.capability_registry<detail::http_client_registry>()) {
        return apply_deadline(registry->get(alias, services.capability_scope(), services.stop_token()));
    }
    throw std::system_error(make_error_code(http_client_errc::not_configured), "http client is not configured");
}

}  // namespace

namespace detail {

const worker_ref& http_client_worker(const http_client& client) noexcept {
    return client.worker();
}

http_executor http_from_services(const_worker_services services) {
    return resolve_http(services, default_capability_alias);
}

http_executor http_from_services(const_worker_services services, std::string_view alias) {
    return resolve_http(services, alias);
}

}  // namespace detail

http_client_installer use_http_client(http_client_config config) {
    return http_client_installer(std::move(config));
}

http_client_installer use_http_client_worker(http_client_worker_config config) {
    return http_client_installer(std::move(config));
}

http_client_installer clear_http_clients() noexcept {
    return http_client_installer{};
}

void http_client_installer::operator()(worker_capability_catalog& catalog) const {
    if (std::holds_alternative<std::monostate>(action_)) {
        catalog.erase<detail::http_client_registry>();
        return;
    }
    if (const auto* config = std::get_if<http_client_config>(&action_)) {
        const auto* existing = catalog.existing_factory<detail::http_client_registry, http_registry_factory>();
        const http_client_worker_config worker_config = existing != nullptr ? existing->worker_config_ : http_client_worker_config{};
        detail::http_client_definition_type replacement{config->alias_, detail::http_client_config_storage(*config)};
        auto definitions = catalog.updated_definitions<detail::http_client_registry, http_registry_factory>(std::move(replacement));
        catalog.provide<detail::http_client_registry>(http_registry_factory{std::move(definitions), worker_config});
        return;
    }
    const auto& worker_config = std::get<http_client_worker_config>(action_);
    const auto* existing = catalog.existing_factory<detail::http_client_registry, http_registry_factory>();
    std::vector<detail::http_client_definition_type> definitions;
    if (existing != nullptr) {
        definitions.reserve(existing->definitions_.size());
        for (const auto& entry : existing->definitions_) {
            definitions.push_back(entry);
        }
    }
    catalog.provide<detail::http_client_registry>(http_registry_factory{std::move(definitions), worker_config});
}

}  // namespace ruvia
