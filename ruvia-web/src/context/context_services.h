#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "context/context_connection.h"
#include "context/context_response_output.h"
#include "context/context_transport.h"
#include "ruvia/context.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_error.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"

namespace ruvia::detail {

using http_error_handler_ref = function_ref<task<http_response>(context&, http_error_view)>;
using http_not_found_handler_ref = function_ref<task<http_response>(context&)>;

// The request tail retains the effective router after a borrowed dispatch
// restores the listener's selection. A nested dispatch has its own owner.
struct dispatched_router_scope final {
    std::shared_ptr<const void> owner_{};
    context_router_binding router_{};
    bool response_coding_disabled_{};

    [[nodiscard]] bool active() const noexcept {
        return router_.routes_ != nullptr;
    }
};

// Shared accounting, effective client identity and the original arrival are
// inherited as one value. Coding negotiation and recovery are never inherited.
struct context_request_lineage final {
    request_io_metrics* io_metrics_{};
    const connection_info* connection_info_{};
    std::optional<std::chrono::steady_clock::time_point> pinned_arrival_{};
};

// The request tail, not a context or a middleware frame, spans every response
// replacement. Pin the policy snapshot and borrow only the tail's own request.
class context_cors_policy final {
public:
    context_cors_policy(const http_request& request, const http_cors_policy* host) noexcept :
        request_(request),
        host_(host) {}

    [[nodiscard]] const http_cors_policy* host() const noexcept {
        return host_;
    }
    void select_options_handler(bool selected) noexcept {
        if (resource_options_ && !selected && plan_) {
            plan_.emplace(request_);
        }
        resource_options_ = selected;
    }
    void automatic_options(std::uint32_t methods, std::span<const std::string_view> extensions) noexcept;
    void bind(const std::shared_ptr<const http_cors_policy>& policy);
    void apply(http_response& response) const;

private:
    void decide(const http_cors_policy& policy) const;

    const http_request& request_;
    const http_cors_policy* host_;
    std::shared_ptr<const http_cors_policy> owner_;
    // A tail may predate the parsed request (HTTP/1). Cache the host decision
    // on first use, after dispatch has identified the OPTIONS resource.
    mutable std::optional<http_cors_response_plan> plan_;
    bool resource_options_{};
};

struct context_request_tail_state final {
    context_request_lineage lineage_{};
    dispatched_router_scope* router_scope_{};
    context_cors_policy* cors_{};
    std::optional<http_response_coding_selection> response_coding_{};
};

// The listener's route selection can be shadowed for one router dispatch.
// Only the router binding, not that route's body ceiling, applies to children.
struct context_routing_overlay final {
    context_router_binding router_{};
    std::size_t route_body_limit_{};
    bool request_stream_cleared_{};
};

// A copyable service view for one request. The connection and router name
// its origin; transport borrows, response output and the tail are local.
class context_services final {
public:
    explicit context_services(const connection_context_services& connection) noexcept :
        origin_{&connection},
        routing_{connection.router_},
        io_(connection.worker_stop_token()) {}
    context_services(connection_context_services&&) = delete;

    [[nodiscard]] constexpr const context_worker_services& worker_policy() const noexcept {
        return *origin_.connection_->worker_services_;
    }

    [[nodiscard]] const worker_ref& worker() const noexcept {
        return origin_.connection_->worker();
    }

    [[nodiscard]] const ::ruvia::stop_token& worker_stop_token() const noexcept {
        return origin_.connection_->worker_stop_token();
    }

    [[nodiscard]] const ::ruvia::stop_token& stop_token() const noexcept {
        return io_.stop_token();
    }

    [[nodiscard]] context_request_io& io() noexcept {
        return io_;
    }
    [[nodiscard]] const context_request_io& io() const noexcept {
        return io_;
    }

    [[nodiscard]] inbound_buffer_account* inbound_buffers() const noexcept {
        return origin_.connection_->inbound_buffers_;
    }

    [[nodiscard]] const context_router_binding& router() const noexcept {
        return routing_.router_;
    }

    [[nodiscard]] const route_table* routes() const noexcept {
        return router().routes_;
    }

    [[nodiscard]] detail::rate_limiter* rate_limiter() const noexcept {
        return router().rate_limiter_ != nullptr ? router().rate_limiter_ : worker_policy().rate_limiter_;
    }

    void bind_routes(const route_table& routes) noexcept {
        routing_.router_.routes_ = &routes;
    }
    void bind_routes(route_table&&) = delete;

    void bind_router(context_router_binding router) noexcept {
        routing_.router_ = router;
        routing_.request_stream_cleared_ = true;
    }

    void dispatch_router(std::shared_ptr<const void> owner, context_router_binding router) noexcept {
        if (tail_ != nullptr) {
            auto& scope = *tail_->router_scope_;
            scope.owner_ = std::move(owner);
            scope.router_ = router;
            // The router takes over the callback's target, including misses.
            tail_->cors_->select_options_handler(false);
        }
        bind_router(router);
    }

    [[nodiscard]] context_routing_overlay& routing() noexcept {
        return routing_;
    }

    // Ceiling for this request's decoded Content-Encoding representation. A
    // route's body_limit bounds what the route reads, not only the wire
    // bytes: a small compressed body must not inflate past it up to the
    // worker-wide bound.
    [[nodiscard]] constexpr std::size_t max_decoded_request_body_bytes() const noexcept {
        const auto max_worker = worker_policy().max_decoded_body_bytes_;
        return routing_.route_body_limit_ != 0 && routing_.route_body_limit_ < max_worker ? routing_.route_body_limit_ : max_worker;
    }

    void bind_route_body_limit(std::size_t limit) noexcept {
        routing_.route_body_limit_ = limit;
    }

    [[nodiscard]] constexpr std::size_t route_body_limit() const noexcept {
        return routing_.route_body_limit_;
    }

    [[nodiscard]] request_io_metrics* io_metrics() const noexcept {
        return tail_ != nullptr ? tail_->lineage_.io_metrics_ : nullptr;
    }

    [[nodiscard]] context_cors_policy& cors() const noexcept {
        return *tail_->cors_;
    }

    void disable_response_coding() const noexcept {
        if (tail_ != nullptr) {
            tail_->router_scope_->response_coding_disabled_ = true;
        }
    }

    void bind_early_data(bool value) noexcept {
        origin_.early_data_ = value;
    }
    [[nodiscard]] bool early_data() const noexcept {
        return origin_.early_data_;
    }

    void reset_request(request_reset_code error) const {
        if (auto* control = io_.stream_control()) {
            if (!control->reset_requested_) {
                control->reset_requested_ = true;
                control->reset_(error);
            }
        } else {
            abort_connection();
        }
    }

    [[nodiscard]] context_response_output& response_output() noexcept {
        return response_output_;
    }

    [[nodiscard]] const context_response_output& response_output() const noexcept {
        return response_output_;
    }

    void bind_response_stream(response_stream_channel& value) noexcept {
        response_output_ = context_response_output(value);
    }

    [[nodiscard]] std::size_t dispatch_depth() const noexcept {
        return origin_.dispatch_depth_;
    }

    // Server-owned static-file policy. When response compression is enabled,
    // static_file() may negotiate an indexed precompressed variant. It never
    // performs request-time file compression.
    [[nodiscard]] constexpr bool precompressed_static_files() const noexcept {
        return worker_policy().precompressed_static_files_;
    }

    [[nodiscard]] constexpr std::optional<timeout_duration> file_io_timeout() const noexcept {
        return worker_policy().file_io_timeout_;
    }

    [[nodiscard]] const connection_failure_sink& connection_failure() const noexcept {
        return *worker_policy().connection_failure_;
    }

    // The request's Accept-Encoding selection as admission folded it, or
    // null for a context created outside admission. A failed negotiation is a
    // selection whose acceptable() is false.
    [[nodiscard]] const http_response_coding_selection* response_coding() const noexcept {
        return (tail_ != nullptr && tail_->response_coding_) ? &*tail_->response_coding_ : nullptr;
    }

    [[nodiscard]] const std::optional<std::chrono::steady_clock::time_point>& pinned_arrival() const noexcept {
        static constexpr std::optional<std::chrono::steady_clock::time_point> none{};
        return tail_ != nullptr ? tail_->lineage_.pinned_arrival_ : none;
    }

    [[nodiscard]] constexpr const connection_info& get_connection_info() const noexcept {
        return (tail_ != nullptr && tail_->lineage_.connection_info_ != nullptr) ? *tail_->lineage_.connection_info_ : origin_.connection_->info_;
    }

    // The connection metadata one request sees. Identical to get_connection_info() unless
    // the peer is a configured trusted proxy, in which case its forwarding
    // headers name the client. Resolved per request rather than per connection:
    // each keep-alive request may carry different forwarding headers. Admission
    // resolves it once and stores it on http_response_tail, so every context
    // created for the request reads get_connection_info().
    [[nodiscard]] connection_info resolve_connection_info(const http_request& request) const noexcept;

    // The RFC 9110 §7.4 facts of the transport connection, never of a
    // forwarded hop: whether its peer is a trusted gateway, and the
    // certificate it presented (null for cleartext and for subrequests).
    [[nodiscard]] constexpr bool peer_trusted() const noexcept {
        return origin_.dispatch_depth_ == 0 && origin_.connection_->peer_trusted_;
    }

    [[nodiscard]] constexpr tls_served_certificate* served_certificate() const noexcept {
        return origin_.dispatch_depth_ == 0 ? origin_.connection_->served_certificate_ : nullptr;
    }
    [[nodiscard]] connection_lifecycle* connection_lifecycle_value() const noexcept {
        return origin_.connection_->lifecycle_;
    }

    void set_connection_close_reason(connection_close_reason reason) const noexcept {
        origin_.connection_->set_connection_close_reason(reason);
    }
    [[nodiscard]] std::shared_ptr<void> connection_state() const noexcept {
        return origin_.connection_->connection_state();
    }
    void abort_connection() const noexcept {
        origin_.connection_->abort_connection();
        io_.stop_request_waits();
    }
    [[nodiscard]] bool connection_aborted() const noexcept {
        return origin_.connection_->connection_aborted();
    }

    [[nodiscard]] std::string_view remote_address() const noexcept {
        return get_connection_info().remote_text_;
    }

    [[nodiscard]] constexpr std::string_view alternative_service() const noexcept {
        return origin_.dispatch_depth_ == 0 ? origin_.connection_->alternative_service_ : std::string_view{};
    }

    // Empty unless the connection's listener uses http_dispatch::request_stream.
    [[nodiscard]] constexpr request_stream_callback_ref request_stream() const noexcept {
        return origin_.dispatch_depth_ != 0 || routing_.request_stream_cleared_ ? request_stream_callback_ref{} : origin_.connection_->request_stream_;
    }

private:
    friend class http_response_tail;

    struct request_origin final {
        const connection_context_services* connection_;
        std::uint8_t dispatch_depth_{};
        bool early_data_{};
    };

    // Only the tail can derive a child. Default construction of every local
    // member excludes parent body, transport, cancellation hooks and output.
    context_services(const context_services& parent, const ::ruvia::stop_token& stop) noexcept :
        origin_(parent.origin_),
        routing_{parent.router()},
        io_(stop) {
        ++origin_.dispatch_depth_;
    }

    request_origin origin_;
    context_routing_overlay routing_;
    context_request_io io_;
    context_request_tail_state* tail_{};
    context_response_output response_output_{};
};

inline context_services connection_context_services::make_request_services() const& noexcept {
    return context_services(*this);
}

void apply_alternative_service(http_response& response, std::string_view value);
[[nodiscard]] bool is_inbound_request_cancellation(const std::exception_ptr& exception, const context_services& services) noexcept;
void rethrow_if_inbound_request_cancellation(const std::exception_ptr& exception, const context_services& services);

}  // namespace ruvia::detail
