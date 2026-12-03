#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/io_context.hpp>

#include "context_services.h"
#include "http_client_ip.h"
#include "http_client_pool.h"
#include "http_client_registry.h"
#include "http_client_types.h"
#include "http_protocol.h"
#include "rate_limit.h"
#include "rate_limiting.h"
#include "stop_token.h"
#include "task.h"
#include "timeout_duration.h"
#include "worker_ref.h"
#include "worker_state.h"
#ifdef RUVIA_ENABLE_DATABASE
#include "db_config_storage.h"
#endif
#ifdef RUVIA_ENABLE_REDIS
#include "redis_pool.h"
#endif

// The application capabilities one worker owns: databases, Redis, HTTP
// clients, worker state and the rate limiter, from startup to retirement.
namespace ruvia {
class env;
}  // namespace ruvia

namespace ruvia::detail {

struct connection_failure_sink;
#ifdef RUVIA_ENABLE_DATABASE
class db_registry;
#endif
#ifdef RUVIA_ENABLE_REDIS
class redis_registry;
#endif

// Type-erased lifecycle operations for an optional worker-local capability
// registry (database or Redis). Registered lazily by the corresponding backend
// translation unit so binaries that never configure DB or Redis do not pull
// their pools or native drivers into the static link closure.
struct erased_capability_ops final {
    void (*destroy_)(void*) noexcept {nullptr};
    bool (*empty_)(const void*) noexcept {nullptr};
    task<void> (*connect_)(void*){nullptr};
    void (*close_now_)(void*) noexcept {nullptr};
};

class erased_capability_registry final {
public:
    constexpr erased_capability_registry() noexcept = default;
    erased_capability_registry(void* instance, const erased_capability_ops* ops) noexcept :
        instance_(instance),
        ops_(ops) {}
    ~erased_capability_registry() {
        reset();
    }

    erased_capability_registry(const erased_capability_registry&) = delete;
    erased_capability_registry& operator=(const erased_capability_registry&) = delete;
    erased_capability_registry(erased_capability_registry&& other) noexcept :
        instance_(std::exchange(other.instance_, nullptr)),
        ops_(std::exchange(other.ops_, nullptr)) {}
    erased_capability_registry& operator=(erased_capability_registry&& other) noexcept {
        if (this != &other) {
            reset();
            instance_ = std::exchange(other.instance_, nullptr);
            ops_ = std::exchange(other.ops_, nullptr);
        }
        return *this;
    }

    void reset() noexcept {
        auto* const instance = std::exchange(instance_, nullptr);
        const auto* const ops = std::exchange(ops_, nullptr);
        if (instance != nullptr && ops != nullptr && ops->destroy_ != nullptr) {
            ops->destroy_(instance);
        }
    }

    [[nodiscard]] void* raw() const noexcept {
        return instance_;
    }

    [[nodiscard]] bool empty() const noexcept {
        return instance_ == nullptr || ops_ == nullptr || ops_->empty_ == nullptr || ops_->empty_(instance_);
    }

    [[nodiscard]] task<void> connect() {
        return ops_->connect_(instance_);
    }

    void close_now() noexcept {
        if (instance_ != nullptr && ops_ != nullptr && ops_->close_now_ != nullptr) {
            ops_->close_now_(instance_);
        }
    }

private:
    void* instance_{nullptr};
    const erased_capability_ops* ops_{nullptr};
};

#ifdef RUVIA_ENABLE_REDIS
struct redis_capability_backend final {
    void* (*create_)(asio::io_context&, std::span<const redis_definition_type>, const worker_ref&){nullptr};
    erased_capability_ops ops_{};
};

void register_redis_capability_backend(const redis_capability_backend& backend) noexcept;
#endif

#ifdef RUVIA_ENABLE_DATABASE
struct db_capability_backend final {
    void* (*create_)(asio::io_context&, const worker_ref&, std::span<const db_definition>, redis_registry*){nullptr};
    erased_capability_ops ops_{};
};

void register_db_capability_backend(const db_capability_backend& backend) noexcept;
#endif

struct worker_capability_definitions final {
#ifdef RUVIA_ENABLE_DATABASE
    std::span<const db_definition> databases_{};
#endif
#ifdef RUVIA_ENABLE_REDIS
    std::span<const redis_definition_type> redis_{};
#endif
    std::span<const worker_state_definition> worker_states_{};
    std::span<const http_client_definition_type> http_clients_{};
};

struct worker_capability_options final {
    std::optional<rate_limit_rule> default_rate_limit_{};
    route_rate_limit_presence route_rate_limits_{route_rate_limit_presence::absent};
    std::size_t rate_limit_capacity_{default_rate_limit_capacity_per_worker};
    std::size_t max_decoded_body_bytes_{default_max_buffered_body_bytes};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    http_client_worker_config http_client_worker_{};
    const env* env_{nullptr};
    const http_client_ip_extractor* trusted_proxies_{nullptr};
    bool precompressed_static_files_{false};
    // The server write_timeout_ bounding a file response's open on the pool.
    std::optional<timeout_duration> file_io_timeout_{};
    // The worker's connection failure outlet; required.
    const connection_failure_sink* connection_failure_{nullptr};
};

// Owns every application capability attached to one worker. Construction,
// startup, request exposure, and shutdown all follow this single ownership
// boundary; none of these registries is process-global or shared by workers.
// start()/stop() are the one worker bring-up and retirement chain, shared by
// the server worker and test_app. Both run on the owning worker.
class worker_capabilities final {
public:
    worker_capabilities(asio::io_context& io_context, const worker_ref& worker_value, worker_capability_definitions definitions, worker_capability_options options);
    worker_capabilities(asio::io_context&, worker_ref&&, worker_capability_definitions, worker_capability_options) = delete;

    worker_capabilities(const worker_capabilities&) = delete;
    worker_capabilities& operator=(const worker_capabilities&) = delete;

    // Creates the per-worker state, then connects remote capabilities. A
    // failure retires everything this call started before rethrowing.
    [[nodiscard]] task<void> start();
    // Interrupts capability I/O; idempotent. Retirement completes in stop().
    void close_now() noexcept;
    // Closes capability I/O, joins in-flight client work, then destroys the
    // per-worker state. Safe after a failed or skipped start().
    [[nodiscard]] task<void> stop();

    [[nodiscard]] context_services make_context_services(const stop_token& stop_token);
    context_services make_context_services(stop_token&&) = delete;
    [[nodiscard]] worker_client_registry_view client_registries() noexcept;
    [[nodiscard]] const worker_state_registry& worker_states() const noexcept;
    [[nodiscard]] const env* app_env() const noexcept {
        return options_.env_;
    }

    // Owner thread, together with adoption of the first routed table.
    void adopt_route_rate_limiter(rate_limiter& prepared) noexcept {
        rate_limiter_.adopt_route_storage(prepared);
    }

private:
    const worker_ref& worker_;
#ifdef RUVIA_ENABLE_REDIS
    erased_capability_registry redis_;
#endif
#ifdef RUVIA_ENABLE_DATABASE
    erased_capability_registry databases_;
#endif
    http_client_worker_services http_client_services_;
    http_client_registry http_clients_;
    worker_state_registry worker_states_;
    rate_limiter rate_limiter_;
    worker_capability_options options_;
    context_worker_services worker_services_;
};

}  // namespace ruvia::detail

namespace ruvia {

class http_client;
class worker_ref;
#ifdef RUVIA_ENABLE_DATABASE
class db_client;
#endif
#ifdef RUVIA_ENABLE_REDIS
class redis_client;
#endif

namespace detail {

// Caller-owned standalone clients a router lends to the requests it
// dispatches. Every entry borrows its client, which must run on the router's
// worker and outlive every dispatch; aliases are unique per client kind. The
// set is sealed with its router, so request-time lookup only reads it.
class borrowed_clients final {
public:
    borrowed_clients();
    borrowed_clients(const borrowed_clients&) = delete;
    borrowed_clients& operator=(const borrowed_clients&) = delete;

    [[nodiscard]] bool empty() const noexcept;

    void bind_http_client(const worker_ref& worker, std::string_view alias, const http_client& client);
    [[nodiscard]] const http_client* http_clients(std::string_view alias) const noexcept;

#ifdef RUVIA_ENABLE_DATABASE
    void bind_db(const worker_ref& worker, std::string_view alias, const db_client& client);
    [[nodiscard]] const db_client* db(std::string_view alias) const noexcept;
#endif

#ifdef RUVIA_ENABLE_REDIS
    void bind_redis(const worker_ref& worker, std::string_view alias, const redis_client& client);
    [[nodiscard]] const redis_client* redis(std::string_view alias) const noexcept;
#endif

private:
    template <typename client_type>
    struct alias_entry final {
        std::string alias_;
        const client_type* client_;
    };

    std::vector<alias_entry<http_client>> http_clients_;
#ifdef RUVIA_ENABLE_DATABASE
    std::vector<alias_entry<db_client>> databases_;
#endif
#ifdef RUVIA_ENABLE_REDIS
    std::vector<alias_entry<redis_client>> redis_;
#endif
};

}  // namespace detail
}  // namespace ruvia
