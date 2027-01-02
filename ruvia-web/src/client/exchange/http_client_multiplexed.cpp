#include "client/exchange/http_client_multiplexed.h"

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <chrono>
#include <exception>
#include <memory>
#include <utility>
#include <variant>

#include "client/exchange/http_client_request_storage.h"
#include "client/http2/http2_client_stream.h"
#include "client/http3/http3_client_stream.h"
#include "client/pool/http_client_pool.h"
#include "client/response/http_client_response_state.h"
#include "ruvia/http_client_types.h"
#include "ruvia/http_protocol.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {
namespace {

struct response_pin_deleter final {
    void operator()(http_client_response_state* response) const noexcept {
        response->release_reference();
    }
};

// A failed exchange may already have retired. A live informational callback
// precludes retry, so the response can only be bound to its original stream.
void settle_informational(http_client_response_state& response, std::exception_ptr failure) noexcept {
    response.flags_.informational_active_ = false;
    response.visit_stream([&response, &failure](auto& stream) noexcept {
        // On transport failure the driver publishes the error at retirement.
        // Keep the final head gated until that error is visible.
        if (stream.failed()) {
            response.flags_.informational_failed_ = true;
            return;
        }
        if (!failure && !stream.retry_) {
            try {
                stream.read_progress();
            } catch (...) {
                failure = std::current_exception();
            }
        }
        if (failure) {
            response.flags_.informational_failed_ = true;
            response.failure_ = failure;
            stream.fail(std::move(failure), client_stream_failure::operation);
        }
        stream.signal_.notify();
        response.body_signal_.notify();
    });
    // The driver may already have released the pool slot. The caller still
    // owns anything borrowed by the callback until this delivery returns.
    response.head_signal_.notify();
}

// Pin the response and callback fields, never the connection or a stream
// address across application code. The pool's task group joins this delivery.
[[nodiscard]] task<void> deliver_informational(std::unique_ptr<http_client_response_state, response_pin_deleter> pin, operation_deadline timeout) {
    auto response = std::move(pin);
    std::exception_ptr failure;
    try {
        co_await yield(response->memory_domain().worker());
        co_await response->dispatch_informational(timeout);
    } catch (...) {
        failure = std::current_exception();
    }
    settle_informational(*response, std::move(failure));
}

}  // namespace

multiplexed_client_stream::multiplexed_client_stream(http_client_response_state& response, const client_exchange_deadline_tracker& deadlines) :
    response_(response),
    deadlines_(deadlines),
    signal_(response.memory_domain().worker()) {
    if (const auto* request = response.exchange_control()->request_) {
        websocket_ = request->websocket();
        if (response.pool_->policy().addresses_origin(*request)) {
            origin_target_ = request->target();
        }
    }
}

bool multiplexed_client_stream::pending() const noexcept {
    return !failed() && (response_.informational_active() || (!done_ && !retry_));
}

bool multiplexed_client_stream::peer_stalled(std::uint64_t session_inputs) const noexcept {
    // Local admission timeouts say nothing about the peer's health.
    return id_.has_value() && input_mark_ == session_inputs;
}

void multiplexed_client_stream::begin_exchange(std::uint64_t session_inputs, bool arm_read) {
    input_mark_ = session_inputs;
    deadlines_.begin_exchange(arm_read);
    schedule();
}

// Moving a deadline later needs no re-registration. An earlier wake rechecks
// the current deadline, including any suspension for consumer backpressure.
void multiplexed_client_stream::schedule() {
    const auto deadline = deadlines_.earliest_deadline();
    if ((!deadline && !timer_at_) || (deadline && timer_at_ && *timer_at_ <= *deadline)) {
        return;
    }
    timer_.cancel();
    timer_at_.reset();
    if (!deadline) {
        return;
    }
    if (!timer_.schedule(signal_.worker(), *deadline, [this](worker_timer_status outcome) noexcept {
        on_timer(outcome);
    })) {
        throw_http_client_wait_failure(wait_status::worker_stopping, "HTTP stream");
    }
    timer_at_ = deadline;
}

void multiplexed_client_stream::on_timer(worker_timer_status outcome) noexcept {
    timer_at_.reset();
    if (failed()) {
        return;
    }
    if (outcome == worker_timer_status::expired && deadlines_.expired()) {
        response_.visit_stream([](auto& stream) noexcept {
            stream.timeout();
        });
        return;
    }
    try {
        if (outcome == worker_timer_status::cancelled) {
            throw_http_client_wait_failure(wait_status::worker_stopping, "HTTP stream");
        }
        schedule();
    } catch (...) {
        response_.visit_stream([](auto& stream) noexcept {
            stream.fail(std::current_exception(), client_stream_failure::operation);
        });
    }
}

bool multiplexed_client_stream::read_suppressed() const noexcept {
    return response_.informational_active() || (credit_ && !response_.accepted_tunnel());
}

void multiplexed_client_stream::read_progress() {
    deadlines_.on_read_progress(read_suppressed());
    schedule();
}

void multiplexed_client_stream::begin_write() {
    deadlines_.begin_write();
    schedule();
}

void multiplexed_client_stream::write_progress() {
    const auto now = std::chrono::steady_clock::now();
    deadlines_.on_write_progress(now);
    deadlines_.on_send_progress(read_suppressed(), now);
    schedule();
}

void multiplexed_client_stream::end_write() {
    deadlines_.end_write();
    schedule();
}

void multiplexed_client_stream::return_credit() noexcept {
    credit_.reset();
    response_.visit_stream([](auto& stream) noexcept {
        stream.wake_writer();
    });
}

void multiplexed_client_stream::release_credit() noexcept {
    if (!credit_) {
        return;
    }
    return_credit();
    // A tunnel's idle budget measures wire activity, not local consumption.
    if (!response_.accepted_tunnel() && !failed() && !done_ && !retry_) {
        try {
            read_progress();
        } catch (...) {
            response_.visit_stream([](auto& stream) noexcept {
                stream.fail(std::current_exception(), client_stream_failure::operation);
            });
        }
    }
}

void multiplexed_client_stream::detach() noexcept {
    timer_.cancel();
    timer_at_.reset();
    if (response_.informational_active()) {
        response_.request_informational_stop();
    }
    if (credit_) {
        return_credit();
    }
    response_.attempt().flow_.emplace<std::monostate>();
}

void multiplexed_client_stream::receive(http_stream_informational_head_event& event) {
    const auto content_signal = event.request_content_signal();
    response_.retain_informational(std::move(event).take_head(), content_signal);
    if (response_.has_informational_callback() && !response_.informational_active()) {
        response_.flags_.informational_active_ = true;
        response_.retain_reference();
        try {
            response_.pool_->tasks().spawn(deliver_informational(std::unique_ptr<http_client_response_state, response_pin_deleter>(&response_), deadlines_.active_deadline()));
        } catch (...) {
            settle_informational(response_, std::current_exception());
            return;
        }
    }
    read_progress();
}

void multiplexed_client_stream::receive(http_stream_response_head_event& event) {
    const auto signal = event.request_content_signal();
    const bool ended = event.stream_ended();
    const auto status = event.head().received_status();
    const auto protocol = event.head().protocol_version();
    retain_http_client_binary_response_head(response_, std::move(event).take_head());
    if (websocket_) {
        accept_extended_connect_websocket_response(*websocket_, status.status(), response_.head_.headers_, ended, protocol == http_protocol_version::http2 ? "invalid HTTP/2 WebSocket handshake response" : "invalid HTTP/3 WebSocket handshake response");
    }
    publish_http_client_final_head(response_, response_.pool_->policy(), {
                                                                             .status_ = status,
                                                                             .protocol_version_ = protocol,
                                                                             .request_content_signal_ = signal,
                                                                             .origin_target_ = origin_target_,
                                                                             .opens_tunnel_ = response_.tunnel() && status.status().is_successful(),
                                                                         });
    deadlines_.on_final_head(response_.accepted_tunnel() != nullptr, read_suppressed());
    schedule();
}

void multiplexed_client_stream::receive(http_stream_data_event& event) {
    auto credit = std::move(event).take_credit();
    if (!response_.append_received_data_event(event)) {
        throw client_failure_exception(make_error_code(http_client_errc::response_too_large), "HTTP response exceeds byte budget");
    }
    if (!response_.collecting_wire_body() && credit.valid()) {
        if (credit_) {
            credit_->merge(std::move(credit));
        } else {
            credit_.emplace(std::move(credit));
        }
    }
    read_progress();
}

void multiplexed_client_stream::receive(http_stream_message_end_event& event) {
    response_.set_trailers(std::move(event).take_trailers());
    check_response_decode_deadline(response_, deadlines_.active_deadline());
    deadlines_.on_receive_complete();
    response_.flags_.complete_ = true;
    done_ = true;
    schedule();
    response_.body_signal_.notify();
}

void multiplexed_client_stream::receive(const http_stream_tunnel_end_event&) {
    auto* const tunnel = response_.accepted_tunnel();
    if (!tunnel) {
        throw client_failure_exception(make_error_code(http_client_errc::protocol_error), "unexpected HTTP tunnel end");
    }
    tunnel->receive_ended_ = true;
    deadlines_.on_receive_complete();
    schedule();
    response_.body_signal_.notify();
}

void multiplexed_client_stream::complete_websocket() noexcept {
    done_ = true;
    response_.flags_.complete_ = true;
    auto& output = response_.tunnel()->output_;
    output.finish();
    output.notify_chunk();
    response_.body_signal_.notify();
}

}  // namespace ruvia::detail

#endif
