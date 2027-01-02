#pragma once

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/execution_context.hpp>

#include "capability/worker_state.h"
#include "context/context_services.h"
#include "ruvia/detail/worker_io_timer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"

namespace ruvia {
class env;
}  // namespace ruvia

namespace ruvia::detail {

struct http_server_options;
class worker_retained_io_service;

[[nodiscard]] bool is_worker_shutdown_error(const std::error_code& error) noexcept;

[[nodiscard]] retained_io_token active_retained_io_token(asio::execution_context& context, const worker_ref& worker) noexcept;

struct worker_capability_definitions final {
    worker_capability_plan plan_{};
    std::span<const worker_state_definition> worker_states_{};
};

// Drivers borrow this stable owner before the host is sealed. User factories,
// startup, and reverse retirement all run on the worker, not the configuring
// thread. No capability instance is shared between workers.
class worker_capabilities final {
public:
    worker_capabilities(worker_ref worker, const http_server_options& options RUVIA_LIFETIMEBOUND);
    ~worker_capabilities();

    worker_capabilities(const worker_capabilities&) = delete;
    worker_capabilities& operator=(const worker_capabilities&) = delete;

    // Creates the per-worker state, then connects remote capabilities. A
    // failure retires everything this call started before rethrowing.
    [[nodiscard]] task<void> start(worker_capability_definitions definitions);
    void activate_retained_io();
    void release_retained_io() noexcept;
    [[nodiscard]] bool has_retained_io() const noexcept {
        return retained_io_ && static_cast<bool>(*retained_io_);
    }
    [[nodiscard]] retained_io_token retained_io() const& noexcept RUVIA_LIFETIMEBOUND {
        return retained_io_ ? retained_io_->token() : retained_io_token{};
    }
    retained_io_token retained_io() const&& = delete;
    // Interrupts independent capabilities immediately. A successfully started
    // provider stays usable until its dependants are joined in stop().
    void close_now() noexcept;
    // Synchronous teardown fallback when stop() cannot run on the owning worker.
    void retire_immediately() noexcept;
    // Joins in reverse startup order, closing each provider before its own
    // join. Safe after a failed or skipped start().
    [[nodiscard]] task<void> stop();

    [[nodiscard]] connection_context_services make_connection_context_services(const stop_token& stop_token);
    connection_context_services make_connection_context_services(stop_token&&) = delete;
    [[nodiscard]] worker_client_registry_view client_registries() const noexcept {
        return worker_services_.clients_;
    }
    [[nodiscard]] const worker_state_registry* worker_states() const noexcept;
    [[nodiscard]] const env* app_env() const noexcept {
        return worker_services_.env_;
    }

private:
    void reset() noexcept;

    worker_ref worker_;
    const http_server_options& options_;
    std::optional<worker_capability_runtime> runtime_;
    std::optional<worker_state_registry> worker_states_;
    context_worker_services worker_services_;
    enum class phase : std::uint8_t { cold,
        interruptible,
        closing };
    phase phase_{phase::cold};
    worker_retained_io_service* retained_io_service_{nullptr};
    std::optional<retained_io_lease> retained_io_{};
};

// Caller-owned standalone clients a router lends to the requests it
// dispatches. Every entry borrows its client, which must run on the router's
// worker and outlive every dispatch; aliases are unique per client kind. The
// set is sealed with its router, so request-time lookup only reads it.
class borrowed_clients final {
public:
    borrowed_clients() = default;
    borrowed_clients(const borrowed_clients&) = delete;
    borrowed_clients& operator=(const borrowed_clients&) = delete;

    [[nodiscard]] bool empty() const noexcept {
        return bindings_.empty();
    }
    void bind(const worker_ref& worker, const borrowed_client_installer& binding);
    void bind(const worker_ref& worker, const void* key, worker_id client_worker, std::string_view alias, const void* client);
    [[nodiscard]] const void* find(const void* key, std::string_view alias) const noexcept;

private:
    struct binding_type final {
        const void* key_;
        std::string alias_;
        const void* client_;
    };

    [[nodiscard]] std::vector<binding_type>::const_iterator lower_bound(const void* key, std::string_view alias) const noexcept;

    std::vector<binding_type> bindings_;
};

}  // namespace ruvia::detail
