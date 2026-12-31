#pragma once

#include <cstdint>
#include <exception>
#include <optional>
#include <system_error>
#include <variant>

#include "client/exchange/http_client_deadlines.h"
#include "client/pool/http_client_alt_svc.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "transport/tls/client_tls.h"

namespace ruvia::detail {

class client_advertisement_inbox;
struct http_client_config_storage;
class http_client_request_storage;
class http_client_response_state;

[[nodiscard]] std::optional<std::error_code> http_client_failure_code(const std::exception_ptr& failure) noexcept;

// Drivers report facts, not permission to replay. A stream-local failure
// never enters connection recovery.
enum class client_attempt_status : std::uint8_t {
    complete,
    alternative_failed,
    extended_connect_unavailable,
    unprocessed,
    unprocessed_http11,
    http11_required,
};

// Keep an existing exception intact. An HTTP/2 driver with only an I/O
// error code need not allocate an exception just to retry.
struct client_connection_loss final {
    std::exception_ptr failure_{};
    [[noreturn]] void rethrow() const;
};

using client_attempt_result = std::variant<client_attempt_status, client_connection_loss>;

// One resolved request (one redirect hop). A protocol switch cannot renew the
// total deadline, the retry allowance or permission to send early data.
class client_request_execution final {
public:
    client_request_execution(const http_client_request_storage& request, http_client_response_state& response, const stop_token& stop, operation_deadline total, const http_client_config_storage& config, client_advertisement_inbox& advertisements);
    client_request_execution(const client_request_execution&) = delete;
    client_request_execution& operator=(const client_request_execution&) = delete;

    // Called after the driver, cancellation registration and lease retire.
    [[nodiscard]] bool advance(const client_attempt_result& result);
    [[nodiscard]] client_alpn tcp_offer() const noexcept {
        return offer_;
    }
#ifdef RUVIA_ENABLE_HTTP3
    [[nodiscard]] bool use_http3() const noexcept {
        return http3_;
    }
    [[nodiscard]] const http_client_alt_svc_selection* alternative() const noexcept {
        return alternative_ ? &*alternative_ : nullptr;
    }
    [[nodiscard]] bool may_send_early() const noexcept;
#endif

    const http_client_request_storage& request_;
    http_client_response_state& response_;
    const stop_token& stop_;
    client_exchange_deadline_tracker deadlines_;

private:
    [[nodiscard]] bool may_replay() const noexcept;
    void fallback(client_attempt_status status);
    void retry(client_attempt_status status);
    void retry(const client_connection_loss& loss);

    client_alpn offer_;
    bool retried_{};
#ifdef RUVIA_ENABLE_HTTP3
    bool http3_{};
    std::optional<http_client_alt_svc_selection> alternative_;
#endif
};

}  // namespace ruvia::detail
