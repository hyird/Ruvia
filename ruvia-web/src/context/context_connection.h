#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ruvia/connection_info.h"
#include "ruvia/http_client_ip.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_uri.h"
#include "ruvia/request_stream.h"
#include "ruvia/stop_token.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"
#include "server/connection/connection_lifecycle.h"
#include "server/server_options.h"
#include "transport/inbound_buffer.h"

namespace ruvia::detail {

class rate_limiter;
class route_table;
class tls_served_certificate;
class worker_state_registry;

struct context_worker_services final {
    std::reference_wrapper<const worker_ref> worker_;
    worker_client_registry_view clients_{worker_client_registry_view::detached()};
    rate_limiter* rate_limiter_{};
    const ruvia::env* env_{};
    std::size_t max_decoded_body_bytes_{default_max_buffered_body_bytes};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    const worker_state_registry* states_{};
    bool precompressed_static_files_{};
    // Bounds each blocking-pool wait of a file response's open, as the body
    // reads the transport waits on are bounded: the server write_timeout_.
    std::optional<timeout_duration> file_io_timeout_{};
    std::optional<timeout_duration> handler_timeout_{};
    // Where a file response's real faults (no blocking pool, a stalled open)
    // are reported; the worker's connection failure outlet, never null.
    const connection_failure_sink* connection_failure_{};
    const http_client_ip_extractor* trusted_proxies_{};
};

// One immutable router selection: admission, nested dispatch and late
// recovery must always resolve worker resources against the same table.
struct context_router_binding final {
    const route_table* routes_{};
    rate_limiter* rate_limiter_{};
    const borrowed_clients* clients_{};
    const worker_state_registry* states_{};
};

class context_services;

// Immutable per-connection / per-worker services block. Constructed once per
// connection (or per test_app dispatch) on the session frame that strictly
// outlives every dispatched request coroutine, and borrowed via a single
// pointer by lightweight per-request context_services values.
class connection_context_services final {
public:
    connection_context_services() = delete;

    connection_context_services(const context_worker_services& services_value, const ::ruvia::stop_token& stop_token_value) :
        worker_services_(&services_value),
        worker_stop_token_(stop_token_value) {
        if (!worker_services_->worker_.get().valid()) {
            throw std::invalid_argument("context services require a valid worker");
        }
    }
    connection_context_services(context_worker_services&&, const ::ruvia::stop_token&) = delete;
    connection_context_services(const context_worker_services&, ::ruvia::stop_token&&) = delete;

    [[nodiscard]] context_services make_request_services() const& noexcept;
    context_services make_request_services() const&& = delete;

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return worker_services_->worker_.get();
    }

    [[nodiscard]] const ::ruvia::stop_token& worker_stop_token() const noexcept {
        return worker_stop_token_.get();
    }

    [[nodiscard]] const ::ruvia::stop_token& stop_token() const noexcept {
        return worker_stop_token_.get();
    }

    [[nodiscard]] constexpr const connection_info& get_connection_info() const noexcept {
        return info_;
    }

    [[nodiscard]] std::string_view remote_address() const noexcept {
        return info_.remote_text_;
    }

    [[nodiscard]] connection_lifecycle* connection_lifecycle_value() const noexcept {
        return lifecycle_;
    }

    void note_connection_request() const noexcept {
        if (lifecycle_ != nullptr) {
            lifecycle_->note_request();
        }
    }

    void set_connection_close_reason(connection_close_reason reason) const noexcept {
        if (lifecycle_ != nullptr) {
            lifecycle_->set_reason(reason);
        }
    }

    [[nodiscard]] std::shared_ptr<void> connection_state() const noexcept {
        return lifecycle_ == nullptr ? std::shared_ptr<void>{} : lifecycle_->state();
    }

    void abort_connection() const noexcept {
        if (lifecycle_ != nullptr) {
            lifecycle_->abort();
        }
    }

    [[nodiscard]] bool connection_aborted() const noexcept {
        return lifecycle_ != nullptr && lifecycle_->aborted();
    }

    [[nodiscard]] constexpr request_stream_callback_ref request_stream() const noexcept {
        return request_stream_;
    }

    [[nodiscard]] constexpr std::string_view alternative_service() const noexcept {
        return alternative_service_;
    }

    [[nodiscard]] constexpr bool peer_trusted() const noexcept {
        return peer_trusted_;
    }

    [[nodiscard]] constexpr tls_served_certificate* served_certificate() const noexcept {
        return served_certificate_;
    }

    void bind_inbound_buffers(inbound_buffer_account& account) noexcept {
        inbound_buffers_ = &account;
    }
    void bind_inbound_buffers(inbound_buffer_account&&) = delete;

    void bind_routes(const route_table& routes_value) noexcept {
        router_.routes_ = &routes_value;
    }
    void bind_routes(route_table&&) = delete;

    void bind_router_capabilities(const borrowed_clients* clients, const worker_state_registry* states) noexcept {
        router_.clients_ = clients;
        router_.states_ = states;
    }

    [[nodiscard]] connection_context_services with_inbound_buffers(inbound_buffer_account& account) const noexcept {
        auto copy = *this;
        copy.inbound_buffers_ = &account;
        return copy;
    }
    connection_context_services with_inbound_buffers(inbound_buffer_account&&) const = delete;

    [[nodiscard]] connection_context_services with_connection_lifecycle(connection_lifecycle& lifecycle) const noexcept {
        auto copy = *this;
        copy.lifecycle_ = &lifecycle;
        copy.info_.assign_endpoints(lifecycle.endpoint_snapshot());
        if (lifecycle.forwarding_trust_restricted()) {
            const auto& hop = lifecycle.nearest_hop();
            copy.peer_trusted_ = copy.peer_trusted_ && hop.has_value() && copy.trusts_peer(*hop);
        }
        return copy;
    }

    // Views borrow connection-owned storage and remain valid for every context
    // created while that connection is dispatched. `connection_id` is the
    // worker's connection_info::connection_id() for the connection, zero without one.
    [[nodiscard]] connection_context_services with_plain_transport(std::uint64_t connection_id, std::string_view remote_address, std::uint16_t remote_port, http_scheme scheme = http_scheme::http) const noexcept {
        auto copy = *this;
        copy.info_ = connection_info::plain(transport_endpoints(connection_id, remote_address, remote_port), remote_address, scheme);
        copy.peer_trusted_ = trusts_peer(copy.info_.remote().address());
        copy.served_certificate_ = nullptr;
        return copy;
    }

    template <typename traits_type, typename allocator_type>
    connection_context_services with_plain_transport(std::uint64_t, std::basic_string<char, traits_type, allocator_type>&&, std::uint16_t, http_scheme = http_scheme::http) const = delete;

    // The transport's views borrow the connection's SSL, which outlives it.
    [[nodiscard]] connection_context_services with_tls_transport(std::uint64_t connection_id, std::string_view remote_address, std::uint16_t remote_port, const tls_connection_transport& transport, tls_served_certificate& served_certificate) const noexcept {
        auto copy = *this;
        copy.info_ = connection_info::tls(transport_endpoints(connection_id, remote_address, remote_port), remote_address, transport);
        copy.peer_trusted_ = trusts_peer(copy.info_.remote().address());
        copy.served_certificate_ = &served_certificate;
        return copy;
    }

    template <typename traits_type, typename allocator_type>
    connection_context_services with_tls_transport(std::uint64_t, std::basic_string<char, traits_type, allocator_type>&&, std::uint16_t, const tls_connection_transport&, tls_served_certificate&) const = delete;

    [[nodiscard]] connection_context_services with_request_stream(request_stream_callback_ref callback) const noexcept {
        auto copy = *this;
        copy.request_stream_ = callback;
        return copy;
    }

    // `value` borrows listener-owned storage that outlives the connection.
    [[nodiscard]] connection_context_services with_alternative_service(std::string_view value) const noexcept {
        auto copy = *this;
        copy.alternative_service_ = value;
        return copy;
    }

    template <typename traits_type, typename allocator_type>
    connection_context_services with_alternative_service(std::basic_string<char, traits_type, allocator_type>&&) const = delete;

private:
    friend class context_services;

    [[nodiscard]] bool trusts_peer(const ip_address& remote_address) const noexcept {
        return worker_services_->trusted_proxies_ != nullptr && worker_services_->trusted_proxies_->is_trusted_proxy(remote_address);
    }

    // Provisional until with_connection_lifecycle() supplies the local side.
    [[nodiscard]] static connection_endpoints transport_endpoints(std::uint64_t connection_id, std::string_view remote_address, std::uint16_t remote_port) noexcept {
        return connection_endpoints(connection_id, {}, ip_endpoint(ip_address::try_parse(remote_address).value_or(ip_address{}), remote_port));
    }

    const context_worker_services* worker_services_;
    std::reference_wrapper<const ::ruvia::stop_token> worker_stop_token_;
    connection_info info_{connection_info::plain({}, {})};
    inbound_buffer_account* inbound_buffers_{nullptr};
    context_router_binding router_;
    bool peer_trusted_{false};
    tls_served_certificate* served_certificate_{nullptr};
    std::string_view alternative_service_{};
    request_stream_callback_ref request_stream_{};
    connection_lifecycle* lifecycle_{nullptr};
};

}  // namespace ruvia::detail
