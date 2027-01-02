#include "server/http3/http3_session_internal.h"

#if defined(RUVIA_ENABLE_HTTP3)

#include <algorithm>
#include <cstddef>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

#include "ruvia/outbound_bytes.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {

http3_request_body_reader::http3_request_body_reader(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal, http_interim_response_output* continue_output) noexcept :
    multiplexed_request_body_reader_base(stream, signal, continue_output),
    session_(session),
    stream_(stream) {}

bool http3_request_body_reader::stream_aborted() const noexcept {
    return stream_.aborted();
}

void http3_request_body_reader::on_credit_returned() noexcept {
    session_.wake_writer();
}

task<std::size_t> http3_session::dispatch_adapter::await_send_capacity(bool) const {
    auto& signal = *stream_.signal();
    std::optional<multiplexed_stream_signal::output_wait_guard> waiting;
    while (!stream_aborted()) {
        if (const auto available = available_send_capacity()) {
            co_return available;
        }
        if (!waiting) {
            waiting.emplace(signal);
        }
        co_await signal.wait();
    }
    co_return std::size_t{0};
}

http_data_submit_result http3_session::dispatch_adapter::submit_data(const multiplexed_data& data) const {
    const auto id = stream_.id();
    const auto available = data.whole_ || data.shared_ ? available_send_capacity() : 0;
    http_data_submit_result result;
    if (data.whole_ && data.bytes_.size() <= available) {
        result = codec().submit_data(id, std::move(*data.whole_).take_body_bytes(), data.end_);
    } else if (data.shared_) {
        if (available == 0) {
            return {.status_ = http_data_submit_status::backpressured};
        }
        // QUIC adopts only complete submissions. Pin each budget-sized
        // slice through acknowledgement, and reserve FIN for the last.
        const auto count = (std::min)(available, data.bytes_.size());
        auto slice = data.shared_->slice(data.shared_->size() - data.bytes_.size(), count);
        const bool last = count == data.bytes_.size();
        result = codec().submit_data(id, outbound_bytes(std::move(slice)), last ? data.end_ : http_stream_end::keep_open);
        if (!last && result.status_ == http_data_submit_status::complete) {
            result.status_ = http_data_submit_status::backpressured;
        }
    } else {
        result = codec().submit_data(id, data.bytes_, data.end_);
    }
    engine_.wake_writer();
    return result;
}

#if defined(_WIN32)
void http3_session::dispatch_adapter::prepare_response_write() const {
    auto& signal = *stream_.signal();
    stream_.writes_ = http3_datagram_writes::start(signal.worker(), signal.tracker());
}
#endif

task<void> http3_session::dispatch_adapter::await_response_write() const {
    return settle_response_write(false);
}

task<void> http3_session::dispatch_adapter::settle_aborted_response() const {
    return settle_response_write(true);
}

task<void> http3_session::dispatch_adapter::settle_response_write(bool abort_response) const {
    auto& signal = *stream_.signal();
    const multiplexed_stream_signal::output_wait_guard waiting(signal);
    while (!abort_response && stream_.response_write_pending() && !stream_aborted()) {
        co_await signal.wait();
    }
    if (stream_.response_write_pending() && !stream_.aborted()) {
        reset_stream(http3_error_code::internal_error);
    }
#if defined(_WIN32)
    // A queued write is not a local handoff. Take the receipt group only
    // once: a failed send and its dispatch cleanup can both settle the stream.
    auto writes = std::move(stream_.writes_);
    if (writes) {
        co_await writes->completion_.wait();
    }
#endif
    if (abort_response) {
        co_return;
    }
    if (stream_aborted()) {
        throw_multiplexed_reset(signal);
    }
#if defined(_WIN32)
    if (writes->completion_.completed() != writes->submitted_) {
        throw inbound_transport_error(std::make_error_code(std::errc::io_error), "HTTP/3 response datagram write failed");
    }
#endif
}

http3_tunnel_transport::http3_tunnel_transport(http3_session::dispatch_adapter& io) noexcept :
    multiplexed_tunnel_transport_base(*io.stream_.signal(), io.stream_.body_queue()),
    io_(io) {}

task<bool> http3_tunnel_transport::write_datagram(std::string_view payload) {
    // The QUIC owner checks the negotiated frame size and current path MTU;
    // invalid_state selects reliable capsule fallback without consuming it.
    multiplexed_stream_signal::output_wait_guard deadline(signal_);
    for (;;) {
        require_live();
        const auto result = io_.engine_.submit_datagram(io_.stream_.id(), std::as_bytes(std::span(payload.data(), payload.size())));
        if (result == http3_quic_status::accepted) {
            co_return true;
        }
        if (result == http3_quic_status::invalid_state) {
            co_return false;
        }
        if (result != http3_quic_status::would_block) {
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), "HTTP/3 datagram write");
        }
        co_await signal_.wait();
    }
}

void http3_tunnel_transport::require_live() const {
    if (aborted_) {
        throw inbound_transport_error(std::make_error_code(std::errc::operation_canceled), "HTTP/3 tunnel aborted");
    }
    if (io_.stream_aborted()) {
        throw inbound_transport_error(signal_.terminated() ? signal_.terminal_error() : std::make_error_code(std::errc::connection_reset), "HTTP/3 tunnel read");
    }
}

}  // namespace ruvia::detail

#endif
