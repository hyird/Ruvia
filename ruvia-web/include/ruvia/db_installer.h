#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <optional>
#include <string_view>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/db_config.h"
#include "ruvia/db_executor.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class application;
class router;
class test_app;
class db_client;
class worker_capability_catalog;

namespace detail {
[[nodiscard]] db_executor db_from_services(ruvia::const_worker_services services);
[[nodiscard]] db_executor db_from_services(ruvia::const_worker_services services, std::string_view alias);
}  // namespace detail

// Immediate host installer for `host.install(use_db(...))` or
// `host.install(clear_db())` to clear all registered database aliases before start.
class db_installer final {
public:
    void operator()(worker_capability_catalog& catalog) const;
    void operator()(application& app) &&;
    void operator()(test_app& app) &&;
    void operator&() const = delete;

private:
    friend db_installer use_db(db_registration_config config) noexcept;
    friend db_installer use_db(db_config config) noexcept;
    friend db_installer clear_db() noexcept;

    explicit db_installer(std::optional<db_registration_config> config) noexcept :
        config_(std::move(config)) {}

    std::optional<db_registration_config> config_;
};

// Immediate host installer for `host.install(bind_db(alias, client))`.
class borrowed_db_installer final {
public:
    void operator()(::ruvia::router& target) &&;
    void operator()(test_app& target) &&;
    void operator&() const = delete;

private:
    friend borrowed_db_installer bind_db(borrowed_text alias, const db_client& client) noexcept;

    borrowed_db_installer(borrowed_text alias, const db_client& client) noexcept :
        alias_(alias),
        client_(&client) {}

    borrowed_text alias_;
    const db_client* client_;
};

[[nodiscard]] inline db_installer use_db(db_registration_config config) noexcept {
    return db_installer(std::move(config));
}
[[nodiscard]] inline db_installer use_db(db_config config) noexcept {
    return db_installer(db_registration_config{.config_ = std::move(config)});
}
[[nodiscard]] inline db_installer clear_db() noexcept {
    return db_installer(std::nullopt);
}
[[nodiscard]] inline borrowed_db_installer bind_db(borrowed_text alias, const db_client& client RUVIA_LIFETIMEBOUND) noexcept {
    return borrowed_db_installer(alias, client);
}
borrowed_db_installer bind_db(borrowed_text, const db_client&&) = delete;

// Resolves a worker-local database executor from context, request_stream, or
// web_worker_context.
template <typename host_type>
[[nodiscard]] db_executor db(const worker_services_access<host_type>& host) {
    return detail::db_from_services(host.worker_services());
}
template <typename host_type>
[[nodiscard]] db_executor db(const worker_services_access<host_type>& host, std::string_view alias) {
    return detail::db_from_services(host.worker_services(), alias);
}
template <typename host_type>
db_executor db(const worker_services_access<host_type>&&) = delete;
template <typename host_type>
db_executor db(const worker_services_access<host_type>&&, std::string_view) = delete;

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
