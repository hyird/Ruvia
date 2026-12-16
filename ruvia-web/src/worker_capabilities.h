#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <asio/execution_context.hpp>

#include "context_services.h"
#include "http_client_pool.h"
#include "http_client_registry.h"
#include "rate_limit.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_protocol.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/rate_limiting.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_capability.h"
#include "ruvia/worker_ref.h"
#include "worker_io_timer.h"
#include "worker_state.h"

// The application capabilities one worker owns: HTTP clients, worker state,
// the rate limiter, and optional type-erased capability extensions, from
// startup to retirement.
namespace ruvia {
class env;
}  // namespace ruvia

namespace ruvia::detail {

struct connection_failure_sink;
class worker_retained_io_service;

[[nodiscard]] retained_io_token active_retained_io_token(asio::execution_context& context, const worker_ref& worker) noexcept;

struct worker_capability_slot final {
    enum class peer_use : std::uint8_t { none,
        probed,
        retained };

    const void* key_{nullptr};
    erased_capability_registry registry_{};
    peer_use peer_use_{peer_use::none};
    bool closed_{false};

    void close() noexcept {
        if (!std::exchange(closed_, true)) {
            registry_.close_now();
        }
    }
};

// Destroys registered extensions in reverse registration order on teardown or
// partial worker_capabilities construction unwind.
class worker_capability_slot_list final {
public:
    worker_capability_slot_list() = default;
    worker_capability_slot_list(worker_capability_slot_list&&) noexcept = default;
    worker_capability_slot_list& operator=(worker_capability_slot_list&& other) noexcept {
        if (this != &other) {
            clear();
            items_ = std::move(other.items_);
        }
        return *this;
    }
    ~worker_capability_slot_list() {
        clear();
    }

    void reserve(std::size_t count) {
        items_.reserve(count);
    }
    void push_back(worker_capability_slot slot) {
        items_.push_back(std::move(slot));
    }
    void clear() noexcept {
        while (!items_.empty()) {
            items_.pop_back();
        }
    }
    [[nodiscard]] bool empty() const noexcept {
        return items_.empty();
    }
    [[nodiscard]] std::size_t size() const noexcept {
        return items_.size();
    }
    [[nodiscard]] const worker_capability_slot* data() const noexcept {
        return items_.data();
    }
    [[nodiscard]] auto begin() noexcept {
        return items_.begin();
    }
    [[nodiscard]] auto end() noexcept {
        return items_.end();
    }
    [[nodiscard]] auto rbegin() noexcept {
        return items_.rbegin();
    }
    [[nodiscard]] auto rend() noexcept {
        return items_.rend();
    }

private:
    std::vector<worker_capability_slot> items_{};
};

struct worker_capability_definitions final {
    std::span<const worker_capability_extension> extensions_{};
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
    worker_capabilities(const event_loop_ref& loop, worker_capability_definitions definitions, worker_capability_options options);
    ~worker_capabilities();

    worker_capabilities(const worker_capabilities&) = delete;
    worker_capabilities& operator=(const worker_capabilities&) = delete;

    // Creates the per-worker state, then connects remote capabilities. A
    // failure retires everything this call started before rethrowing.
    [[nodiscard]] task<void> start();
    [[nodiscard]] bool has_live_peer_dependencies() const noexcept;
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

    [[nodiscard]] context_services make_context_services(const stop_token& stop_token);
    context_services make_context_services(stop_token&&) = delete;
    [[nodiscard]] worker_client_registry_view client_registries() noexcept;
    [[nodiscard]] std::span<const worker_capability_slot> extension_slots() const noexcept {
        return {extensions_.data(), extensions_.size()};
    }
    [[nodiscard]] const worker_state_registry* worker_states() const noexcept;
    [[nodiscard]] const env* app_env() const noexcept {
        return options_.env_;
    }

    // Owner thread, together with adoption of the first routed table.
    void adopt_route_rate_limiter(rate_limiter& prepared) noexcept {
        rate_limiter_.adopt_route_storage(prepared);
    }

private:
    worker_ref worker_;
    asio::execution_context& io_;
    worker_capability_options options_;
    http_client_worker_services http_client_services_;
    worker_capability_slot_list extensions_;
    std::span<const worker_state_definition> worker_state_definitions_;
    std::optional<worker_state_registry> worker_states_;
    rate_limiter rate_limiter_;
    context_worker_services worker_services_;
    worker_retained_io_service* retained_io_service_{nullptr};
    std::optional<retained_io_lease> retained_io_{};
    bool ready_{false};
    bool stopped_{false};
};

}  // namespace ruvia::detail

namespace ruvia {

class http_client;
class worker_ref;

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
    void set_parent(const borrowed_clients* parent) noexcept;
    [[nodiscard]] const borrowed_clients* parent() const noexcept;
    void set_host_extensions(std::span<const worker_capability_slot> slots) noexcept;
    [[nodiscard]] std::span<const worker_capability_slot> host_extensions() const noexcept;

    void bind_http_client(const worker_ref& worker, std::string_view alias, const http_client& client);
    [[nodiscard]] const http_client* http_clients(std::string_view alias) const noexcept;

    void bind_extension(const void* kind_key, const worker_ref& router_worker, const worker_ref& client_worker, std::string_view alias, const void* client);
    [[nodiscard]] const void* find_extension(const void* kind_key, std::string_view alias) const noexcept;

private:
    struct extension_entry final {
        const void* kind_key_{nullptr};
        std::string alias_;
        const void* client_{nullptr};
    };

    std::vector<extension_entry> extensions_;
    const borrowed_clients* parent_{nullptr};
    std::span<const worker_capability_slot> host_extensions_{};
};

}  // namespace detail
}  // namespace ruvia
