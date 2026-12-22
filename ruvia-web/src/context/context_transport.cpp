#include "context/context_transport.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/error.hpp>

#include "context/context_access.h"
#include "context/context_services.h"
#include "context/http_field_snapshot.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_protocol.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {

bool http_connection_advertisement_output::advertise_origins(std::span<const std::string_view> origins) {
    if (origins_ == nullptr) {
        return false;
    }
    if (origins.size() > max_http_header_bytes / 2) {
        throw std::length_error("too many advertised origins");
    }
    auto bytes_value = origins.size() * 2;
    for (const auto origin : origins) {
        if (origin.size() > max_http_header_bytes - (std::min)(bytes_value, max_http_header_bytes)) {
            throw std::length_error("origin advertisement exceeds its byte bound");
        }
        bytes_value += origin.size();
    }
    return origins_(target_, origins);
}
bool http_connection_advertisement_output::advertise_alternative_service(std::string_view value) {
    if (service_ == nullptr) {
        return false;
    }
    if (value.size() > max_http_header_bytes) {
        throw std::length_error("alternative service advertisement exceeds its byte bound");
    }
    return service_(target_, value);
}
task<void> http_interim_response_output::inform(const http_interim_response_head& response, operation_options operation, context& context_value) {
    if (final_committed_) {
        throw std::logic_error("the final response has already started");
    }
    return scope_.attach(write_owned(response.status(), http_field_snapshot::interim(response.headers()), std::move(operation), context_value));
}
task<void> http_interim_response_output::write_owned(http_status_code status, http_field_snapshot fields, operation_options operation, context& context_value) {
    auto lease = acquire_lane(output_active_, "interim response output is already active");
    if (final_committed_) {
        throw std::logic_error("the final response has already started");
    }
    const http_interim_response_head head(status, fields.view());
    operation_abort_guard interrupt(interrupts_, context_value.worker(), operation, &context_value, &context_access::reset_interrupted_request, "interim response write");
    if (write_sync_ != nullptr) {
        interrupt.throw_if_interrupted();
        write_sync_(target_, head);
        co_return;
    }
    try {
        co_await write_(target_, head);
    } catch (...) {
        interrupt.throw_if_interrupted();
        throw;
    }
    interrupt.throw_if_interrupted();
}
task<void> http_interim_response_output::send_continue() {
    if (try_send_continue_sync() || final_committed_) {
        co_return;
    }
    auto lease = acquire_lane(output_active_, "interim response output is already active");
    co_await write_(target_, http_interim_response_head(http_status::continue_));
}

// Adds the listener's Alt-Svc advertisement (RFC 7838 §3) to a final
// response. An application that set its own Alt-Svc field keeps it: the
// advertisement is a default, never a second, conflicting field.
void apply_alternative_service(http_response& response, std::string_view value) {
    if (!value.empty() && !response.header("Alt-Svc").has_value()) {
        response.header("Alt-Svc", value);
    }
}

[[nodiscard]] bool is_inbound_request_cancellation(const std::exception_ptr& exception, const context_services& services) noexcept {
    if (exception == nullptr || (!services.connection_aborted() && !services.io().request_reset() && !services.worker_stop_token().stop_requested())) {
        return false;
    }
    try {
        std::rethrow_exception(exception);
    } catch (const inbound_transport_error&) {
        return false;
    } catch (const std::system_error& error) {
        const auto& code = error.code();
        return code == std::errc::operation_canceled || code == asio::error::operation_aborted || code == make_error_code(http_client_errc::closing);
    } catch (...) {
        return false;
    }
}

void rethrow_if_inbound_request_cancellation(const std::exception_ptr& exception, const context_services& services) {
    if (is_inbound_request_cancellation(exception, services)) {
        throw inbound_transport_error(asio::error::operation_aborted, "inbound request cancelled");
    }
}

}  // namespace ruvia::detail
