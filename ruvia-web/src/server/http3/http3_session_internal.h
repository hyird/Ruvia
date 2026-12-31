#pragma once

#if defined(RUVIA_ENABLE_HTTP3)

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/cancellation_signal.hpp>

#include "ruvia/http_tunnel.h"
#include "ruvia/task.h"
#include "server/http3/http3_session.h"
#include "server/multiplexed/multiplexed_response_output.h"
#include "server/multiplexed/multiplexed_session_dispatch.h"

// Internal stream I/O adapters shared only by http3_stream_io.cpp and
// http3_session.cpp so http3_session.h stays lean for http3_endpoint.cpp.
namespace ruvia::detail {

// Streaming request-body reader of one HTTP/3 request stream; the body_reader
// facade wraps it for the handler. Each read hands out every byte queued
// since the previous read and returns the previous chunk's receive
// flow-control credit (RFC 9000 §4.1): the peer can send more only once the
// handler has consumed what it sent.
class http3_request_body_reader final : public multiplexed_request_body_reader_base<http3_request_body_reader> {
public:
    static constexpr const char* terminated_error_message = "HTTP/3 connection ended during body read";
    static constexpr const char* reset_error_message = "HTTP/3 request stream reset during body read";

    // continue_output is non-null when the request carries a pending
    // 100-continue expectation: the first read sends it, as the HTTP/1 reader
    // does, so content the handler never reads is never solicited.
    http3_request_body_reader(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal, http_interim_response_output* continue_output) noexcept;

private:
    friend class multiplexed_request_body_reader_base<http3_request_body_reader>;

    [[nodiscard]] bool stream_aborted() const noexcept;
    void on_credit_returned() noexcept;

    http3_session& session_;
    http3_stream& stream_;
};

class http3_tunnel_transport;

struct http3_session::dispatch_adapter final {
    using body_reader_type = http3_request_body_reader;
    using tunnel_transport_type = http3_tunnel_transport;
    using error_type = http3_error_code;
    static constexpr auto cancel_code = error_type::request_cancelled;

    http3_session& engine_;
    http3_stream& stream_;

    [[nodiscard]] http3_quic_connection& codec() const noexcept {
        return engine_.quic();
    }
    void emplace_body_reader(std::optional<body_reader_binding<body_reader_type>>& storage, http_interim_response_output* continue_output) const {
        storage.emplace(engine_.worker(), engine_, stream_, *stream_.signal(), continue_output);
    }
    void reset_stream(error_type code) const noexcept {
        engine_.reset_stream(stream_.id(), code);
    }
    [[nodiscard]] bool stream_aborted() const noexcept {
        return stream_.signal()->stopped() || stream_.aborted();
    }
    void finish() const noexcept {
        engine_.finish_stream_handler(stream_);
    }

    [[nodiscard]] std::size_t available_send_capacity() const noexcept {
        return engine_.http3().available_output_bytes(stream_.id());
    }
    [[nodiscard]] task<std::size_t> await_send_capacity(bool payload = true) const;
    [[nodiscard]] http_data_submit_result submit_data(const multiplexed_data& data) const;
#if defined(_WIN32)
    void prepare_response_write() const;
#endif
    [[nodiscard]] task<void> await_response_write() const;
    [[nodiscard]] task<void> settle_aborted_response() const;

private:
    [[nodiscard]] task<void> settle_response_write(bool abort_response) const;
};

// One duplex HTTP/3 request stream. The session remains its sole QUIC reader
// and writer; this adapter returns flow credit only after consuming DATA.
class http3_tunnel_transport final : public multiplexed_tunnel_transport_base<http3_tunnel_transport> {
public:
    explicit http3_tunnel_transport(http3_session::dispatch_adapter& io) noexcept;

    // Like read_more(): a cancellation emitted on `slot` wakes the wait and
    // `check` runs before every wait; unread input stays queued.
    template <typename check_type>
    [[nodiscard]] task<std::optional<http_tunnel_input>> read_datagram(check_type check, asio::cancellation_slot slot) {
        const wake_assignment assignment(signal_, slot);
        for (;;) {
            require_live();
            // Reliable input is not starved by a native datagram flood.
            if (auto bytes = body_queue_.take_queued(); !bytes.empty()) {
                io_.engine_.wake_writer();
                co_return http_tunnel_input{std::move(bytes), false};
            }
            if (auto payload = io_.stream_.pop_datagram()) {
                co_return http_tunnel_input{std::move(*payload), true};
            }
            if (io_.stream_.request_ended()) {
                co_return std::nullopt;
            }
            check();
            co_await signal_.wait();
        }
    }

    [[nodiscard]] task<bool> write_datagram(std::string_view payload);

private:
    friend class multiplexed_tunnel_transport_base<http3_tunnel_transport>;

    static constexpr auto malformed_code = http3_error_code::message_error;
    void require_live() const;

    http3_session::dispatch_adapter& io_;
};

}  // namespace ruvia::detail

#endif
