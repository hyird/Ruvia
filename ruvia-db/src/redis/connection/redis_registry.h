#pragma once

#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include <asio/io_context.hpp>
#include <asio/ssl/context.hpp>

#include "redis/connection/redis_config_storage.h"
#include "redis/connection/redis_pool.h"
#include "redis/connection/redis_subscription_internal.h"
#include "ruvia/capability_scope.h"
#include "ruvia/operation_options.h"
#include "ruvia/redis_executor.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

// The single backend owner used by standalone clients and application registrations.
// Both pools and the Pub/Sub connections borrow this stable owner's normalized
// configuration, TLS context and worker.
class redis_client_runtime final {
public:
    redis_client_runtime(asio::io_context& io_context, const worker_ref& worker_value, redis_config_storage config);
    redis_client_runtime(asio::io_context&, worker_ref&&, redis_config_storage) = delete;
    ~redis_client_runtime();

    redis_client_runtime(const redis_client_runtime&) = delete;
    redis_client_runtime& operator=(const redis_client_runtime&) = delete;

    [[nodiscard]] task<void> connect(operation_options options = {});
    void close_now() noexcept;
    [[nodiscard]] task<void> join();
    // An application-registry handle; `io_metrics` is the request's counter
    // block, or null outside a request.
    [[nodiscard]] redis_executor executor(capability_scope& scope, request_io_metrics* io_metrics);
    // A standalone client handle, which never belongs to a request.
    [[nodiscard]] redis_executor executor(capability_scope& scope, operation_options options);

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_;
    }
    [[nodiscard]] const redis_config_storage& config() const noexcept {
        return config_;
    }
    // The configuration of the runtime behind an active executor, for a
    // consumer that sizes its own use of that store (the DB query cache).
    [[nodiscard]] static const redis_config_storage& executor_config(const redis_executor& executor) noexcept {
        return executor.runtime_->config();
    }
    [[nodiscard]] redis_pool& general() noexcept {
        return general_;
    }
    [[nodiscard]] redis_pool& blocking() noexcept {
        return blocking_;
    }
    [[nodiscard]] redis_subscription_set& subscriptions() noexcept {
        return subscriptions_;
    }

private:
    redis_config_storage config_;
    worker_ref worker_;
    // One client TLS context per alias, borrowed by every connection of both
    // pools and every subscription; configured only when TLS is enabled.
    asio::ssl::context tls_context_;
    redis_pool general_;
    redis_pool blocking_;
    redis_subscription_set subscriptions_;
    stop_source preparation_stop_;
};

#ifdef RUVIA_ENABLE_REDIS

class redis_registry final {
public:
    redis_registry(asio::io_context& io_context, std::span<const redis_definition_type> redis, worker_ref worker_value);
    ~redis_registry();

    redis_registry(const redis_registry&) = delete;
    redis_registry& operator=(const redis_registry&) = delete;

    task<void> connect(operation_options options = {});
    void close_now() noexcept;
    task<void> join();

    [[nodiscard]] redis_client_runtime& runtime_for(std::optional<std::string_view> alias) const;

private:
    using entry_type = std::unique_ptr<redis_client_runtime>;

    std::vector<entry_type> runtimes_;
    named_capability_index alias_index_;
    bool closing_{false};
};

struct redis_executor_access final {
    [[nodiscard]] static redis_executor make_scoped(
        redis_client_runtime& runtime,
        capability_scope& scope,
        request_io_metrics* io_metrics,
        operation_options options,
        stop_token request_stop) noexcept;

    [[nodiscard]] static redis_executor make_scoped(
        const redis_client& client,
        capability_scope& scope,
        request_io_metrics* io_metrics,
        const stop_token& request_stop);
};

#endif

}  // namespace ruvia::detail
