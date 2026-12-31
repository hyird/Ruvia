#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "client/pool/http_client_pool.h"
#include "client/pool/http_client_registry.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/http_client.h"
#include "ruvia/http_client_types.h"
#include "ruvia/router.h"
#include "ruvia/test_app.h"
#include "ruvia/worker_capability.h"

namespace ruvia {

namespace {

struct http_registry_factory final {
    std::vector<detail::http_client_definition_type> definitions_;

    [[nodiscard]] std::unique_ptr<detail::http_client_registry> operator()(const worker_capability_context& context) const {
        return std::make_unique<detail::http_client_registry>(asio_context(context.loop_), context.loop_.worker(), definitions_, detail::make_http_client_worker_services(context.http_client_worker_));
    }
};

}  // namespace

http_client_installer use_http_client(http_client_config config) {
    return http_client_installer(std::move(config));
}

http_client_installer clear_http_clients() noexcept {
    return http_client_installer{};
}

void http_client_installer::operator()(worker_capability_catalog& catalog) const {
    if (!config_) {
        catalog.erase<detail::http_client_registry>();
        return;
    }
    detail::http_client_definition_type replacement{std::string(config_->alias_.view()), detail::http_client_config_storage(*config_)};
    auto definitions = catalog.updated_definitions<detail::http_client_registry, http_registry_factory>(std::move(replacement));
    catalog.provide<detail::http_client_registry>(http_registry_factory{std::move(definitions)});
}

namespace detail {
struct client_extension_access final {
    template <typename host_type, typename client_type>
    static void bind(host_type& target, const worker_ref& client_worker, std::string_view alias, const client_type& client) {
        (void)target.bind_erased_client_extension(type_key<client_type>(), client_worker, alias, std::addressof(client));
    }
};
}  // namespace detail

void borrowed_http_client_installer::operator()(router& target) && {
    detail::client_extension_access::bind(target, client_->worker(), alias_, *client_);
}

void borrowed_http_client_installer::operator()(test_app& target) && {
    detail::client_extension_access::bind(target, client_->worker(), alias_, *client_);
}

}  // namespace ruvia
