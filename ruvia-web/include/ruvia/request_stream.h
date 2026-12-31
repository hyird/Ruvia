#pragma once

#include <cstdint>
#include <optional>
#include <string_view>

#include "ruvia/capability_scope.h"
#include "ruvia/context.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_header.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/http_tunnel.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/worker_services.h"

namespace ruvia {

class lane_lease;
class request_stream;
class router;

namespace detail {
class response_builder;
class response_stream_channel;
struct request_stream_access;
class router_state;
class websocket_route_endpoint;
// Commits a tunnel request's success head and returns the established tunnel.
using request_stream_tunnel_accept = function_ref<task<http_tunnel_accept_result>(http_status_code, http_tunnel_route_config)>;
// Negotiates against a validated endpoint the caller keeps alive until the
// returned task completes.
using request_stream_websocket_accept = function_ref<task<websocket_accept_result>(const websocket_route_endpoint&)>;

[[nodiscard]] context& exchange_context(request_stream& stream) noexcept;
[[nodiscard]] const context& exchange_context(const request_stream& stream) noexcept;
[[nodiscard]] ::ruvia::capability_scope& context_operation_scope(request_stream& stream) noexcept;
}  // namespace detail

// Response selection, streaming, and file facet returned by
// `request_stream::response()`. Enforces single response selection across
// set(), send(), send_file(), send_static_file(), stream(), accept_tunnel(),
// and accept_websocket().
class request_stream_response final {
public:
    void set(http_response&& response) const;
    [[nodiscard]] context_response_overrides overrides() const noexcept;
    [[nodiscard]] bool committed() const noexcept;

    [[nodiscard]] task<http_response> file(file_response_options options, response_options head = {}) const;
    [[nodiscard]] task<http_response> static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}) const;
    task<http_response> static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}) const = delete;

    [[nodiscard]] task<response_send_result> send(http_response&& response, operation_options operation = {}) const;
    [[nodiscard]] task<response_send_result> send_file(file_response_options options, response_options head = {}, operation_options operation = {}) const;
    [[nodiscard]] task<response_send_result> send_static_file(const static_root_snapshot& root, static_file_response_options options, response_options head = {}, operation_options operation = {}) const;
    task<response_send_result> send_static_file(const static_root_snapshot&&, static_file_response_options, response_options = {}, operation_options = {}) const = delete;
    [[nodiscard]] response_send_progress send_progress() const noexcept;
    [[nodiscard]] response_stream_head stream(response_options head = {}) const;
    [[nodiscard]] response_stream_head stream_text(response_options head = {}) const;
    [[nodiscard]] sse_head stream_sse(response_options head = {}) const;

private:
    friend class request_stream;

    explicit request_stream_response(request_stream& owner) noexcept :
        owner_(&owner) {}

    request_stream* owner_;
};

// One HTTP request an http_dispatch::request_stream listener received over
// HTTP/1.1, HTTP/2 or HTTP/3, handed to its host's request callback instead of
// application routes.
class request_stream final : public worker_services_access<request_stream> {
public:
    request_stream(const request_stream&) = delete;
    request_stream& operator=(const request_stream&) = delete;
    request_stream(request_stream&&) = delete;
    request_stream& operator=(request_stream&&) = delete;

    // Method, target, query, headers, and cookies (and `.raw()` for the
    // underlying `http_request`); the body arrives through body().
    [[nodiscard]] context_request request() const& noexcept RUVIA_LIFETIMEBOUND {
        return context_.request();
    }
    context_request request() const&& = delete;

    [[nodiscard]] context_body body() & noexcept RUVIA_LIFETIMEBOUND {
        return context_body(detail::exchange_context(context_), accept_tunnel_ != nullptr);
    }
    context_body body() && = delete;

    [[nodiscard]] request_stream_response response() & noexcept RUVIA_LIFETIMEBOUND {
        return request_stream_response(*this);
    }
    request_stream_response response() && = delete;

    [[nodiscard]] http_context_transport transport() & noexcept RUVIA_LIFETIMEBOUND {
        return http_context_transport(detail::exchange_context(context_));
    }
    http_context_transport transport() && = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] ::ruvia::stop_token stop_token() const noexcept;
    [[nodiscard]] ::ruvia::stop_token worker_stop_token() const noexcept;

    void set_log_attribute(std::string_view key, std::string_view value) {
        context_.set_log_attribute(key, value);
    }

    [[nodiscard]] bool tunnel_requested() const noexcept;
    [[nodiscard]] bool websocket_requested() const noexcept;
    [[nodiscard]] task<http_tunnel_accept_result> accept_tunnel(http_status_code status = http_status::ok, http_tunnel_route_config config = {}) &;
    [[nodiscard]] task<websocket_accept_result> accept_websocket(websocket_route_config config = {}) &;

private:
    friend struct detail::request_stream_access;
    friend class worker_services_access<request_stream>;
    friend class request_stream_response;
    friend class detail::response_builder;
    friend class http_client_response;
    friend class router;
    friend class detail::router_state;
    friend context& detail::exchange_context(request_stream&) noexcept;
    friend const context& detail::exchange_context(const request_stream&) noexcept;
    friend ::ruvia::capability_scope& detail::context_operation_scope(request_stream&) noexcept;

    request_stream(stream_context& context_value, detail::response_stream_channel& response, const detail::request_stream_tunnel_accept* accept_tunnel, const detail::request_stream_websocket_accept* accept_websocket = nullptr) :
        context_(context_value),
        response_(response),
        accept_tunnel_(accept_tunnel),
        accept_websocket_(accept_websocket),
        operation_scope_(context_value.worker()) {}

    [[nodiscard]] ruvia::worker_services services() const noexcept {
        return context_.services().with_operation_scope(operation_scope_);
    }

    [[nodiscard]] context& exchange_context() const noexcept {
        return detail::exchange_context(context_);
    }

    [[nodiscard]] ::ruvia::capability_scope& operation_scope() const noexcept {
        return operation_scope_;
    }

    [[nodiscard]] task<http_tunnel_accept_result> accept_tunnel_impl(http_status_code status, http_tunnel_route_config config);
    [[nodiscard]] task<websocket_accept_result> accept_websocket_impl(websocket_route_config config);
    [[nodiscard]] lane_lease claim_websocket_accept();

    stream_context& context_;
    detail::response_stream_channel& response_;
    // Null unless tunnel_requested().
    const detail::request_stream_tunnel_accept* accept_tunnel_;
    const detail::request_stream_websocket_accept* accept_websocket_;
    mutable ::ruvia::capability_scope operation_scope_;
    bool routed_{false};
};

namespace detail {

[[nodiscard]] inline context& exchange_context(request_stream& stream) noexcept {
    return stream.exchange_context();
}
[[nodiscard]] inline const context& exchange_context(const request_stream& stream) noexcept {
    return stream.exchange_context();
}
[[nodiscard]] inline ::ruvia::capability_scope& context_operation_scope(request_stream& stream) noexcept {
    return stream.operation_scope();
}

}  // namespace detail

// Host-owned handler of every http_dispatch::request_stream listener.
using request_stream_callback = move_only_function<task<void>(request_stream&) const>;

}  // namespace ruvia
