#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <variant>

#include "context/context_access.h"
#include "context/response_coding_policy.h"
#include "context/response_send_tracker.h"
#include "file/static_root_index.h"
#include "routing/rate_limit.h"
#include "routing/route_table.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http_cors.h"
#include "ruvia/http_error.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_response.h"
#include "ruvia/ip_address.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_abort.h"
#include "ruvia/server_observation.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "server/server_options.h"

// Protocol sessions frame messages; shared admission decides coding, client
// identity, expectations, rate limits, body ceilings and endpoint kind.

namespace ruvia::detail {

class http1_deferred_access_log;
class http_request_admission;

// The deployment limits that shape admission. Servers build it from their
// options; a subrequest builds it from its parent (no rate limit and no
// target-origin check: the parent request already passed both).
struct http_request_admission_policy final {
    std::optional<std::size_t> max_stream_body_bytes_{};
    std::size_t max_buffered_body_bytes_{};
    bool apply_rate_limit_{true};
    // RFC 9110 §7.4: answer 421 when the connection cannot carry the target
    // (plan_http_target_origin against the services' transport facts).
    bool verify_target_origin_{true};
    [[nodiscard]] static http_request_admission_policy server(const http_server_options& options) noexcept;
};

struct http_request_admission_input final {
    const route_resolution& resolution_;
    // The protocol's Expect plan, when it defers the rejection to Web.
    const http_server_expectation_plan* expectation_{};
    // The arrival instant rate-limit decisions use, pinned by an owner that
    // replays requests at chosen instants (test_app); empty reads the steady
    // clock at each decision.
    std::optional<std::chrono::steady_clock::time_point> pinned_arrival_{};
    bool reject_unsafe_early_data_{false};
};

// Effective request-body ceiling for protocol admission. A route may only tighten the deployment limit.
[[nodiscard]] protocol_byte_limit http_request_body_limit(const route_resolution& resolution, const http_request_admission_policy& policy) noexcept;

// A server-layer rejection decided before any handler ran. It outlives the
// scope that decided it and crosses the suspension of the error handler that
// answers it, so it owns its error: the message is copied inline into an
// http_protocol_error and only the code stays a view of static storage.
class http_request_rejection final {
public:
    [[nodiscard]] static http_request_rejection error(const http_protocol_error& error) noexcept {
        return http_request_rejection(error, std::nullopt);
    }
    // `code` must name static storage (empty selects the status default);
    // `message` is copied.
    [[nodiscard]] static http_request_rejection error(http_status_code status, static_text code, std::string_view message) noexcept {
        return http_request_rejection(http_protocol_error(status, code, message), std::nullopt);
    }

    [[nodiscard]] static http_request_rejection rate_limited(rate_limit_decision rejection) noexcept;

    // A view of this rejection's own storage.
    [[nodiscard]] http_error_view error() const& noexcept RUVIA_LIFETIMEBOUND {
        return http_error_view{.status_ = error_.status(), .code_ = error_.code(), .message_ = std::string_view(error_.what())};
    }
    http_error_view error() const&& = delete;

    [[nodiscard]] const rate_limit_decision* rate_limit() const& noexcept RUVIA_LIFETIMEBOUND {
        return rate_limit_ ? &*rate_limit_ : nullptr;
    }
    const rate_limit_decision* rate_limit() const&& = delete;

private:
    http_request_rejection(const http_protocol_error& error, std::optional<rate_limit_decision> rate_limit) noexcept :
        error_(error),
        rate_limit_(rate_limit) {}

    http_protocol_error error_;
    std::optional<rate_limit_decision> rate_limit_;
};

// Answers a rejection through the application's error handler, adding the
// rate-limit headers when that is why the request was refused. The task owns
// the rejection, so the error view the handler reads lives in its frame.
[[nodiscard]] task<http_response> respond_http_request_rejection(const route_table& routes, const http_request& request, http_request_rejection rejection, const context_services& services);

// Result of the synchronous first preparation pass. ready() is null only when
// a blocking-pool encode or the application error handler must be awaited
// through http_response_tail::finish_prepare().
class http_response_preparation final {
public:
    [[nodiscard]] const prepared_application_response* ready() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<prepared_application_response>(&state_);
    }
    const prepared_application_response* ready() const&& = delete;

    http_response_preparation(const http_response_preparation&) = default;
    http_response_preparation(http_response_preparation&&) noexcept = default;
    http_response_preparation& operator=(const http_response_preparation&) = delete;
    http_response_preparation& operator=(http_response_preparation&&) = delete;

private:
    friend class http_response_tail;

    struct deferred_type final {
        http_response_coding_policy policy_;
        buffered_response_recovery recovery_;
        // Without a saved recovery step, encode on the blocking pool first.
        std::optional<buffered_response_recovery_step> pending_step_;
    };

    explicit http_response_preparation(prepared_application_response ready) noexcept :
        state_(ready) {}
    explicit http_response_preparation(http_response_coding_policy policy) noexcept :
        state_(deferred_type{policy, {}, std::nullopt}) {}
    http_response_preparation(http_response_coding_policy policy, buffered_response_recovery recovery, buffered_response_recovery_step pending_step) noexcept :
        state_(deferred_type{policy, recovery, pending_step}) {}

    std::variant<prepared_application_response, deferred_type> state_;
};

// The post-response tail: final representation preparation (CORS,
// compression, 406/500 recovery through the application error handler) and
// the access-log record of the committed status.
class http_response_tail final {
public:
    http_response_tail(const http_request& request, std::chrono::steady_clock::time_point start) noexcept :
        request_(&request),
        start_(start) {}

    http_response_tail(const http_response_tail&) = delete;
    http_response_tail& operator=(const http_response_tail&) = delete;

    // Bind only a request-local view. Its borrows end before this host frame
    // releases the tail, including on parse failure and cancellation.
    void bind_services(context_services& services) & noexcept;
    [[nodiscard]] context_services bind_subrequest(const context_services& parent, const stop_token& stop) & noexcept;
    context_services bind_subrequest(const context_services&, stop_token&&) & = delete;

    [[nodiscard]] http_request_admission admit(const http_request_admission_input& input, const http_request_admission_policy& policy, context_services& services) &;
    [[nodiscard]] task<void> dispatch_buffered(const route_table& routes, const http_request_admission_input& input, const http_request_admission_policy& policy, context_services& services, http_response& response) &;

    [[nodiscard]] const http_response_coding_policy& coding_policy() const& noexcept RUVIA_LIFETIMEBOUND {
        static constexpr http_response_coding_policy disabled = http_response_coding_policy::disabled();
        return router_scope_.response_coding_disabled_ ? disabled : coding_policy_;
    }
    const http_response_coding_policy& coding_policy() const&& = delete;

    [[nodiscard]] const route_table& effective_routes(const route_table& host_routes) const noexcept {
        return router_scope_.active() ? *router_scope_.router_.routes_ : host_routes;
    }

    [[nodiscard]] context_services effective_services(const context_services& host_services) const noexcept {
        if (!router_scope_.active()) {
            return host_services;
        }
        auto bound = host_services;
        bound.bind_router(router_scope_.router_);
        return bound;
    }

    // A generated terminal response must not inherit the negotiated coding
    // promise (and must not be transformed again).
    void disable_response_coding() noexcept {
        coding_policy_ = http_response_coding_policy::disabled();
    }
    // The CORS policy the response streams and buffered responses of this
    // request apply; null when none does.
    [[nodiscard]] static const http_cors_policy* cors(const http_server_options& options) noexcept {
        return options.cors_.has_value() ? &*options.cors_ : nullptr;
    }

    // All arguments borrow the current request owner through completion. Only
    // an uncommitted response may enter. The common response (no blocking-pool
    // encode, no recovery) completes here without a coroutine frame.
    [[nodiscard]] http_response_preparation prepare(http_response& response, const http_server_options& options, const worker_ref& worker) const;

    // Completes a preparation whose ready() is null, with the arguments given
    // to prepare(). The application error handler runs at most once here.
    [[nodiscard]] task<prepared_application_response> finish_prepare(const http_response_preparation& preparation, http_response& response, const http_server_options& options, const route_table& routes, const context_services& services) const;

    [[nodiscard]] response_send_tracker& send_tracker() & noexcept RUVIA_LIFETIMEBOUND {
        return send_tracker_;
    }

    // Records a terminal outcome whose final status was committed. A single
    // null check when no access log is configured.
    void record_access(const access_log_sink& access_log, http_status_code status) const noexcept;

    // Keeps the record of a pipelined response held back for a coalesced
    // write whose head completes at output offset `head_end`; the log reports
    // it once that write commits the head. A no-op without an access log.
    void defer_access(const access_log_sink& access_log, http1_deferred_access_log& deferred, std::size_t head_end, http_status_code status) const;

private:
    const http_request* request_;
    http_response_coding_policy coding_policy_{http_response_coding_policy::disabled()};
    ip_address remote_address_{};
    ip_address client_address_{};
    std::chrono::steady_clock::time_point start_;
    std::string_view alternative_service_;
    request_io_metrics io_metrics_{};
    response_send_tracker send_tracker_;
    dispatched_router_scope router_scope_{};
    std::optional<connection_info> resolved_connection_info_{};
    context_request_tail_state tail_state_{};
};

enum class http_request_endpoint : std::uint8_t {
    // Rejections: answer rejection() through respond_http_request_rejection.
    rejection,
    // RFC 8470 §5.2: replay-unsafe 0-RTT request answered directly with 425.
    too_early,
    // Admitted endpoints (resolved() is non-null for all but buffered).
    websocket,
    tunnel,
    response_stream,
    buffered,
};

class http_request_admission final {
public:
    [[nodiscard]] http_request_endpoint endpoint() const noexcept {
        return endpoint_;
    }

    [[nodiscard]] const http_request_rejection* rejection() const& noexcept RUVIA_LIFETIMEBOUND {
        return rejection_ ? &*rejection_ : nullptr;
    }
    const http_request_rejection* rejection() const&& = delete;

    // Null for unresolved requests (404/405/OPTIONS/document root).
    [[nodiscard]] const resolved_route* resolved() const& noexcept RUVIA_LIFETIMEBOUND {
        return resolved_;
    }
    const resolved_route* resolved() const&& = delete;

    // Meaningful for endpoint() == tunnel.
    [[nodiscard]] tunnel_request_kind tunnel_kind() const noexcept {
        return tunnel_kind_;
    }

    [[nodiscard]] protocol_byte_limit body_limit() const noexcept {
        return body_limit_;
    }

    [[nodiscard]] static_file_selection_mode static_file_mode() const noexcept {
        return static_file_mode_;
    }

private:
    friend class http_response_tail;

    explicit http_request_admission(static_file_selection_mode mode) noexcept :
        static_file_mode_(mode) {}

    static_file_selection_mode static_file_mode_;
    std::optional<http_request_rejection> rejection_;
    const resolved_route* resolved_{};
    protocol_byte_limit body_limit_{protocol_byte_limit::unlimited()};
    http_request_endpoint endpoint_{http_request_endpoint::buffered};
    tunnel_request_kind tunnel_kind_{tunnel_request_kind::connect};
};

}  // namespace ruvia::detail
