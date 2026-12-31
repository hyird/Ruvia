#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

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
#include "ruvia/operation_options.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_timer.h"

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

// Only a request introducing a deadline owns a timer. The worker may reset
// the transport; cancellation from another thread only forwards the stop.
class handler_timeout final {
public:
    handler_timeout(const context_services& services, operation_deadline::clock_type::time_point deadline);
    void expire() noexcept;
    void disarm() noexcept {
        timer_.cancel();
    }
    [[nodiscard]] const stop_token& token() const noexcept {
        return token_;
    }

private:
    request_stream_control* stream_;
    connection_lifecycle* connection_;
    bool expired_{};
    stop_source stop_;
    stop_token token_{stop_.token()};
    stop_registration parent_stop_;
    worker_timer_registration timer_;
};

// Bounded, lazily-allocated table of request-scoped access-log attributes.
class request_log_attributes final {
public:
    static constexpr std::size_t max_attributes = 16;
    static constexpr std::size_t max_total_bytes = 4096;

    void set(std::string_view key, std::string_view value) {
        if (key.empty()) {
            return;
        }
        for (std::size_t i = 0; i < owned_.size(); ++i) {
            if (owned_[i].first == key) {
                const auto old_len = owned_[i].second.size();
                const auto base_bytes = total_bytes_ - old_len;
                if (value.size() > max_total_bytes || base_bytes > max_total_bytes - value.size()) {
                    return;
                }
                owned_[i].second.assign(value);
                total_bytes_ = base_bytes + value.size();
                rebuild_views();
                return;
            }
        }
        if (owned_.size() >= max_attributes) {
            return;
        }
        if (key.size() > max_total_bytes || value.size() > max_total_bytes - key.size() || total_bytes_ > max_total_bytes - (key.size() + value.size())) {
            return;
        }
        owned_.emplace_back(std::string(key), std::string(value));
        total_bytes_ += key.size() + value.size();
        rebuild_views();
    }

    [[nodiscard]] std::span<const access_log_attribute> entries() const noexcept {
        return views_;
    }

private:
    void rebuild_views() {
        views_.clear();
        views_.reserve(owned_.size());
        for (const auto& [key, value] : owned_) {
            views_.push_back(access_log_attribute{.key_ = key, .value_ = value});
        }
    }

    std::vector<std::pair<std::string, std::string>> owned_{};
    std::vector<access_log_attribute> views_{};
    std::size_t total_bytes_{0};
};

struct context_request_tail_state final {
    context_request_lineage lineage_{};
    operation_deadline handler_deadline_{};
    std::unique_ptr<handler_timeout> handler_timeout_{};
    dispatched_router_scope* router_scope_{};
    context_cors_policy* cors_{};
    std::optional<http_response_coding_selection> response_coding_{};
    std::string_view route_pattern_{};
    std::unique_ptr<request_log_attributes> log_attributes_{};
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
        return tail_ != nullptr && tail_->handler_timeout_ ? tail_->handler_timeout_->token() : io_.stop_token();
    }

    void enter_handler() const;
    [[nodiscard]] const operation_deadline& handler_deadline() const noexcept {
        return tail_->handler_deadline_;
    }
    [[nodiscard]] bool handler_timed_out() const noexcept {
        if (tail_ == nullptr || !tail_->handler_deadline_.expired()) {
            return false;
        }
        if (tail_->handler_timeout_) {
            tail_->handler_timeout_->expire();
        }
        return true;
    }
    void require_handler_time() const;
    [[nodiscard]] bool finish_handler() const noexcept;
    void enter_long_lived() const;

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

    void set_route_pattern(std::string_view pattern) const noexcept {
        if (tail_ != nullptr) {
            tail_->route_pattern_ = pattern;
        }
    }

    [[nodiscard]] std::string_view route_pattern() const noexcept {
        return tail_ != nullptr ? tail_->route_pattern_ : std::string_view{};
    }

    void set_log_attribute(std::string_view key, std::string_view value) const {
        if (tail_ == nullptr || key.empty()) {
            return;
        }
        if (!tail_->log_attributes_) {
            tail_->log_attributes_ = std::make_unique<request_log_attributes>();
        }
        tail_->log_attributes_->set(key, value);
    }

    [[nodiscard]] std::span<const access_log_attribute> log_attributes() const noexcept {
        if (tail_ == nullptr || !tail_->log_attributes_) {
            return {};
        }
        return tail_->log_attributes_->entries();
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

    void reset_request(request_reset_code error) const noexcept {
        if (auto* control = io_.stream_control()) {
            control->reset(error);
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
