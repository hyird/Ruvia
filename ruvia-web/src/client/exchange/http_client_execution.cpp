#include "client/exchange/http_client_execution.h"

#include <exception>
#include <optional>
#include <system_error>
#include <variant>

#include "client/exchange/http_client_request_storage.h"
#include "client/pool/http_client_advertisement_inbox.h"
#include "client/pool/http_client_config_storage.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_header_views.h"
#include "ruvia/http_message.h"
#include "ruvia/http_request_head_view.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] client_alpn initial_offer(const http_client_request_storage& request, http_scheme scheme) {
    const auto& versions = request.route().versions_;
    if (request.is_upgrade() && !versions.http1_) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "HTTP Upgrade requires HTTP/1.1");
    }
    if (request.is_upgrade() || !versions.http2_) {
        return client_alpn::http11;
    }
    if (!versions.http1_) {
        return client_alpn::http2;
    }
    return scheme == http_scheme::http ? client_alpn::http11 : client_alpn::negotiate;
}

}  // namespace

std::optional<std::error_code> http_client_failure_code(const std::exception_ptr& failure) noexcept {
    try {
        std::rethrow_exception(failure);
    } catch (const client_failure_exception& error) {
        return error.code();
    } catch (...) {
        return std::nullopt;
    }
}

void client_connection_loss::rethrow() const {
    if (failure_) {
        std::rethrow_exception(failure_);
    }
    throw client_failure_exception(make_error_code(http_client_errc::io_error), "upstream closed the HTTP connection");
}

client_request_execution::client_request_execution(const http_client_request_storage& request, http_client_response_state& response, const stop_token& stop, operation_deadline total, const http_client_config_storage& config, [[maybe_unused]] client_advertisement_inbox& advertisements) :
    request_(request),
    response_(response),
    stop_(stop),
    deadlines_(total, {
                          .connect_ = constrain_http_client_timeout(config.connect_timeout_, request.options_.timeouts_.connect_),
                          .read_ = constrain_http_client_timeout(config.read_timeout_, request.options_.timeouts_.read_),
                          .write_ = constrain_http_client_timeout(config.write_timeout_, request.options_.timeouts_.write_),
                          .acquire_ = constrain_http_client_timeout(config.acquire_timeout_, request.options_.timeouts_.acquire_),
                          .tunnel_idle_ = response.tunnel() ? response.tunnel()->config_.idle_timeout_ : std::nullopt,
                          .websocket_ = request.websocket() != nullptr,
                      }),
    offer_(initial_offer(request, config.scheme_)) {
#ifdef RUVIA_ENABLE_HTTP3
    const auto& route = request.route();
    if (route.versions_.http3_ && !request.is_upgrade()) {
        http3_ = !route.versions_.http1_ && !route.versions_.http2_;
        if (!http3_ && !advertisements.alt_svc().empty()) {
            alternative_ = advertisements.alt_svc().select(route);
            http3_ = alternative_.has_value();
        }
    }
#endif
}

bool client_request_execution::may_replay() const noexcept {
    return request_.options_.allow_replay_ && !response_.has_output() && !response_.flags_.head_ready_ && !response_.informational_active() && response_.attempt().informational_delivered_ == 0;
}

#ifdef RUVIA_ENABLE_HTTP3
bool client_request_execution::may_send_early() const noexcept {
    // RFC 8470 §§4–5: don't introduce 0-RTT on a forwarded request or
    // consume a 425 intended for a client on a previous hop.
    return !retried_ && request_.options_.allow_replay_ && !request_.options_.fresh_connection_ && is_http_method_safe(request_.method()) && !request_.has_body() && !response_.has_output() &&
        request_.options_.field_source_ == http_request_field_source::generated && !find_first_http_header(request_.headers(), "Early-Data");
}
#endif

void client_request_execution::fallback(client_attempt_status status) {
    // No HEADERS submitted. Each fallback strictly narrows the route:
    // advertised HTTP/3 -> origin TCP -> HTTP/1 Upgrade.
    if (status == client_attempt_status::extended_connect_unavailable && !request_.websocket()) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "peer did not enable Extended CONNECT");
    }
#ifdef RUVIA_ENABLE_HTTP3
    if (http3_ && alternative_) {
        http3_ = false;
        return;
    }
#endif
    if (offer_ != client_alpn::negotiate) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "peer did not enable Extended CONNECT");
    }
    offer_ = client_alpn::http11;
}

void client_request_execution::retry(client_attempt_status status) {
    // Losing admission before HEADERS consumes no upload bytes. Once submitted,
    // a reset asking for HTTP/1.1 alone does not guarantee non-processing;
    // a GOAWAY exclusion does.
    const bool allowed = !retried_ && (!response_.flags_.request_written_ || may_replay());
    if (status == client_attempt_status::http11_required || status == client_attempt_status::unprocessed_http11) {
        if (offer_ != client_alpn::negotiate || (status == client_attempt_status::http11_required && (!allowed || !is_http_method_idempotent(request_.method())))) {
            throw client_failure_exception(make_error_code(http_client_errc::protocol_unavailable), "upstream requires HTTP/1.1 for this request");
        }
        offer_ = client_alpn::http11;
    }
    if (!allowed) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "HTTP request was not processed and cannot be replayed");
    }
    retried_ = true;
}

void client_request_execution::retry(const client_connection_loss& loss) {
    if (loss.failure_ && http_client_failure_code(loss.failure_) != make_error_code(http_client_errc::io_error)) {
        loss.rethrow();
    }
    if (retried_ || !response_.head_.connection_info_.reused_ || !may_replay() || !is_http_method_idempotent(request_.method()) || response_.attempt().response_started_ || !response_.head_.informational_.empty()) {
        loss.rethrow();
    }
    retried_ = true;
}

bool client_request_execution::advance(const client_attempt_result& result) {
    if (const auto* status = std::get_if<client_attempt_status>(&result)) {
        switch (*status) {
            case client_attempt_status::complete:
                return false;
            case client_attempt_status::alternative_failed:
            case client_attempt_status::extended_connect_unavailable:
                fallback(*status);
                break;
            case client_attempt_status::unprocessed:
            case client_attempt_status::unprocessed_http11:
            case client_attempt_status::http11_required:
                retry(*status);
                break;
        }
    } else {
        retry(std::get<client_connection_loss>(result));
    }
    if (response_.flags_.abandoned_ || stop_.stop_requested()) {
        throw client_failure_exception(std::make_error_code(std::errc::operation_canceled), "HTTP request cancelled before retry");
    }
    if (deadlines_.total_deadline().expired()) {
        throw client_failure_exception(std::make_error_code(std::errc::timed_out), "HTTP request deadline expired before retry");
    }
    response_.exchange_control()->prepare_retry();
    deadlines_.begin_acquire();
    return true;
}

}  // namespace ruvia::detail
