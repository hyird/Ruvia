#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <optional>
#include <string_view>
#include <utility>

#include "ruvia/db_config.h"
#include "ruvia/db_executor.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class worker_capability_catalog;

namespace detail {
[[nodiscard]] db_executor db_from_services(const const_worker_services& services, std::optional<std::string_view> alias = {});
}  // namespace detail

// Immediate host installer for `host.install(use_db(...))` or
// `host.install(clear_db())` to clear all registered database aliases before start.
class db_installer final {
public:
    void operator()(worker_capability_catalog& catalog) const;
    void operator&() const = delete;

private:
    friend db_installer use_db(db_registration_config config) noexcept;
    friend db_installer use_db(db_config config) noexcept;
    friend db_installer clear_db() noexcept;

    explicit db_installer(std::optional<db_registration_config> config) noexcept :
        config_(std::move(config)) {}

    std::optional<db_registration_config> config_;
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
