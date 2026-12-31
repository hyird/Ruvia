#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <optional>
#include <string_view>
#include <utility>

#include "ruvia/borrowed_text.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/redis_config.h"
#include "ruvia/redis_executor.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class redis_client;

namespace detail {
[[nodiscard]] redis_executor redis_from_services(ruvia::const_worker_services services);
[[nodiscard]] redis_executor redis_from_services(ruvia::const_worker_services services, std::string_view alias);
[[nodiscard]] const worker_ref& redis_client_worker(const redis_client& client) noexcept;
}  // namespace detail

// Immediate host installer for `host.install(use_redis(...))` or
// `host.install(clear_redis())` to clear all registered Redis aliases before start.
class redis_installer final {
public:
    void operator()(worker_capability_catalog& catalog) const;
    template <capability_host host_type>
    void operator()(host_type& host) const {
        update_worker_capabilities(host, *this);
    }
    void operator&() const = delete;

private:
    friend redis_installer use_redis(redis_registration_config config) noexcept;
    friend redis_installer use_redis(redis_config config) noexcept;
    friend redis_installer clear_redis() noexcept;

    explicit redis_installer(std::optional<redis_registration_config> config) noexcept :
        config_(std::move(config)) {}

    std::optional<redis_registration_config> config_;
};

// Immediate host installer for `host.install(bind_redis(alias, client))`.
class borrowed_redis_installer final {
public:
    template <borrowed_capability_host host_type>
    void operator()(host_type& target) && {
        detail::capability_host_access::bind_borrowed_client(target, type_key<redis_client>(), detail::redis_client_worker(*client_), alias_.view(), client_);
    }
    void operator&() const = delete;

private:
    friend borrowed_redis_installer bind_redis(borrowed_text alias, const redis_client& client) noexcept;

    borrowed_redis_installer(borrowed_text alias, const redis_client& client) noexcept :
        alias_(alias),
        client_(&client) {}

    borrowed_text alias_;
    const redis_client* client_;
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
[[nodiscard]] inline borrowed_redis_installer bind_redis(borrowed_text alias, const redis_client& client RUVIA_LIFETIMEBOUND) noexcept {
    return borrowed_redis_installer(alias, client);
}
borrowed_redis_installer bind_redis(borrowed_text, const redis_client&&) = delete;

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
