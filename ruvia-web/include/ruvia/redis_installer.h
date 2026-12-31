#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <optional>
#include <string_view>
#include <utility>

#include "ruvia/redis_config.h"
#include "ruvia/redis_executor.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class worker_capability_catalog;

namespace detail {
[[nodiscard]] redis_executor redis_from_services(const const_worker_services& services, std::optional<std::string_view> alias = {});
}  // namespace detail

// Immediate host installer for `host.install(use_redis(...))` or
// `host.install(clear_redis())` to clear all registered Redis aliases before start.
class redis_installer final {
public:
    void operator()(worker_capability_catalog& catalog) const;
    void operator&() const = delete;

private:
    friend redis_installer use_redis(redis_registration_config config) noexcept;
    friend redis_installer use_redis(redis_config config) noexcept;
    friend redis_installer clear_redis() noexcept;

    explicit redis_installer(std::optional<redis_registration_config> config) noexcept :
        config_(std::move(config)) {}

    std::optional<redis_registration_config> config_;
};

[[nodiscard]] inline redis_installer use_redis(redis_registration_config config) noexcept {
    return redis_installer(std::move(config));
}
[[nodiscard]] inline redis_installer use_redis(redis_config config) noexcept {
    return redis_installer(redis_registration_config{.config_ = std::move(config)});
}
[[nodiscard]] inline redis_installer clear_redis() noexcept {
    return redis_installer(std::nullopt);
}

// Resolves a worker-local Redis executor from context, request_stream, or
// web_worker_context.
template <typename host_type>
[[nodiscard]] redis_executor redis(const worker_services_access<host_type>& host) {
    return detail::redis_from_services(host.worker_services());
}
template <typename host_type>
[[nodiscard]] redis_executor redis(const worker_services_access<host_type>& host, std::string_view alias) {
    return detail::redis_from_services(host.worker_services(), alias);
}
template <typename host_type>
redis_executor redis(const worker_services_access<host_type>&&) = delete;
template <typename host_type>
redis_executor redis(const worker_services_access<host_type>&&, std::string_view) = delete;

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
