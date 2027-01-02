#include "context/context_transport.h"

#include <algorithm>
#include <cstddef>
#include <exception>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include <asio/error.hpp>

#include "capability/worker_capabilities.h"
#include "context/context_access.h"
#include "context/context_services.h"
#include "context/http_field_snapshot.h"
#include "ruvia/http_protocol.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/worker_timer.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {

handler_timeout::handler_timeout(const context_services& services, operation_deadline::clock_type::time_point deadline) :
    stream_(services.io().stream_control()),
    connection_(services.dispatch_depth() == 0 && stream_ == nullptr ? services.connection_lifecycle_value() : nullptr) {
    services.stop_token().register_callback(parent_stop_, [this]() noexcept {
        stop_.request_stop();
    });
    (void)timer_.schedule(services.worker(), deadline, [this](worker_timer_status status) noexcept {
        if (status == worker_timer_status::expired) {
            expire();
        }
    });
}

void handler_timeout::expire() noexcept {
    if (std::exchange(expired_, true)) {
        return;
    }
    if (stream_ != nullptr) {
        stream_->reset({});
    } else if (connection_ != nullptr) {
        connection_->set_reason(connection_close_reason::timeout);
        connection_->abort();
    }
    stop_.request_stop();
}

void context_services::enter_handler() const {
    // The first context is created after admission, with peer cancellation
    // already bound. Recovery contexts and borrowed routers share this tail.
    const auto& timeout = worker_policy().handler_timeout_;
    if (timeout && dispatch_depth() == 0 && !tail_->handler_timeout_) {
        const auto deadline = deadline_after(timeout->value());
        tail_->handler_timeout_ = std::make_unique<handler_timeout>(*this, deadline);
        tail_->handler_deadline_ = operation_deadline(deadline);
    }
}

void context_services::require_handler_time() const {
    if (handler_timed_out()) {
        throw inbound_transport_error(std::make_error_code(std::errc::timed_out), "handler timed out");
    }
}

bool context_services::finish_handler() const noexcept {
    if (handler_timed_out()) {
        return false;
    }
    if (tail_->handler_timeout_) {
        tail_->handler_timeout_->disarm();
    }
    tail_->handler_deadline_ = {};
    return true;
}

void context_services::enter_long_lived() const {
    if (!finish_handler()) {
        throw inbound_transport_error(std::make_error_code(std::errc::timed_out), "handler timed out");
    }
}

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
    return scope_.attach(write_owned<void>(response.status(), http_field_snapshot::interim(response.headers()), std::move(operation), context_value));
}
task<http_interim_response_output::result_type> http_interim_response_output::try_inform(const http_interim_response_head& response, operation_options operation, context& context_value) {
    return scope_.attach(write_owned<result_type>(response.status(), http_field_snapshot::interim(response.headers()), std::move(operation), context_value));
}
void http_interim_response_output::require_accepted(result_type result) {
    if (!result) {
        throw std::invalid_argument("interim response rejected");
    }
}
template <typename result>
task<result> http_interim_response_output::write_owned(http_status_code status, std::optional<http_field_snapshot> fields, operation_options operation, context& context_value) {
    auto lease = acquire_lane(output_active_, "interim response output is already active");
    if (final_committed_) {
        if constexpr (std::is_void_v<result>) {
            throw std::logic_error("the final response has already started");
        } else {
            co_return tl::unexpected(http_response_head_error::invalid_state);
        }
    }
    if (!fields) {
        if constexpr (std::is_void_v<result>) {
            throw std::invalid_argument("interim response headers exceed their budget");
        } else {
            co_return tl::unexpected(http_response_head_error::invalid_message);
        }
    }
    const http_interim_response_head head(status, fields->view());
    auto reset = [&context_value]() noexcept {
        context_access::reset_interrupted_request(context_value);
    };
    operation_abort_guard interrupt(context_value.worker(), operation, reset, "interim response write");
    result_type submitted;
    if (write_sync_ != nullptr) {
        interrupt.throw_if_interrupted();
        submitted = write_sync_(target_, head);
    } else {
        try {
            submitted = co_await write_(target_, head);
        } catch (...) {
            interrupt.throw_if_interrupted();
            throw;
        }
        interrupt.throw_if_interrupted();
    }
    if constexpr (std::is_void_v<result>) {
        require_accepted(submitted);
    } else {
        co_return submitted;
    }
}
task<void> http_interim_response_output::send_continue() {
    if (try_send_continue_sync() || final_committed_) {
        co_return;
    }
    auto lease = acquire_lane(output_active_, "interim response output is already active");
    require_accepted(co_await write_(target_, http_interim_response_head(http_status::continue_)));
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
    if (exception == nullptr) {
        return false;
    }
    try {
        std::rethrow_exception(exception);
    } catch (const inbound_transport_error&) {
        return false;
    } catch (const std::system_error& error) {
        const auto& code = error.code();
        if (services.worker_stop_token().stop_requested()) {
            return is_worker_shutdown_error(code);
        }
        // Peer EOF and a remote stream reset stop the transport token
        // without necessarily setting the local abort/reset flags. A child
        // dispatch's token can also be stopped independently by its caller.
        return (code == std::errc::operation_canceled || code == asio::error::operation_aborted) &&
            (services.connection_aborted() || services.io().request_reset() || (services.dispatch_depth() == 0 && services.io().stop_token().stop_requested()));
    } catch (...) {
        return false;
    }
}

void rethrow_if_request_terminated(const std::exception_ptr& exception, const context_services& services) {
    if (is_inbound_request_cancellation(exception, services)) {
        throw inbound_transport_error(asio::error::operation_aborted, "inbound request cancelled");
    }
    // A reset or abort is terminal even before a head was committed. Pass
    // independent failures to the driver, not to a replacement response.
    if (exception && (services.connection_aborted() || services.io().request_reset())) {
        std::rethrow_exception(exception);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

task<tl::expected<void, http_response_head_error>> http_context_transport::try_inform(const http_interim_response_head& response_head, operation_options operation) const {
    auto* output = owner_->runtime_services().io().interim_output();
    if (output == nullptr) {
        throw std::logic_error("this dispatch has no transport response output");
    }
    return output->try_inform(response_head, std::move(operation), *owner_);
}

}  // namespace ruvia
