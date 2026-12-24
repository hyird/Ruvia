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
    [[nodiscard]] std::string_view pop_chunk() noexcept;
    void on_credit_returned() noexcept;

    http3_session& session_;
    http3_stream& stream_;
};

// Streaming response sink of one HTTP/3 request stream, the method set
// dispatch_response_stream_with drives: commit() submits the streaming final
// head (an application Content-Length becomes the exact content total),
// write() submits DATA within the stream's output budget, waiting for
// acknowledgements when it is spent, and end() finishes the content or sends
// the trailer section. The HTTP/3 core owns the field mapping and framing.
class http3_response_stream_sink final : public multiplexed_response_stream_sink_base<http3_response_stream_sink, http3_stream> {
public:
    http3_response_stream_sink(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal, http_known_method request_method, worker_codecs& codecs, http_response_coding_selection response_coding, const compression_config* compression, const http_cors_policy* cors) noexcept;

    [[nodiscard]] task<multiplexed_buffered_response_write_result> write_response(http_response& response, http_buffered_response_write_plan plan);
    [[nodiscard]] task<void> await_response_write();
    [[nodiscard]] task<void> settle_aborted_response();
    [[nodiscard]] task<std::size_t> await_send_capacity();

private:
    friend class multiplexed_response_stream_sink_base<http3_response_stream_sink, http3_stream>;

    static constexpr const char* terminated_error_message = "HTTP/3 connection ended during response stream";
    static constexpr const char* sleep_terminated_error_message = "HTTP/3 connection ended during response stream";
    static constexpr const char* reset_error_message = "HTTP/3 response stream reset";
    static constexpr const char* sleep_reset_error_message = "HTTP/3 response stream reset during sleep";

    [[nodiscard]] task<void> settle_response_write(bool abort_response);
    [[nodiscard]] bool stream_aborted() const noexcept;
    void wake_writer() noexcept;
    [[nodiscard]] http_response_stream_commit_plan submit_streaming_head(http_response&& response, http_response_trailer_intent trailer_intent);
    [[nodiscard]] task<http3_data_write_status> write_encoded_data(std::string_view chunk, const shared_bytes* shared);
    void check_encoded_data_write(http3_data_write_status status);
    void finish_stream_response(const http_response_trailer_section& trailer_section);

    http3_session& session_;
};

// One duplex HTTP/3 request stream. The session remains its sole QUIC reader
// and writer; this adapter returns flow credit only after consuming DATA.
class http3_tunnel_transport final : public multiplexed_tunnel_transport_base<http3_tunnel_transport> {
public:
    http3_tunnel_transport(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal) noexcept;

    // Like read_more(): a cancellation emitted on `slot` wakes the wait and
    // `check` runs before every wait; unread input stays queued.
    template <typename check_type>
    [[nodiscard]] task<std::optional<http_tunnel_input>> read_datagram(check_type check, asio::cancellation_slot slot) {
        const wake_assignment assignment(signal_, slot);
        for (;;) {
            require_live();
            // Reliable input is not starved by a native datagram flood.
            if (auto bytes = body_queue_.take_queued(); !bytes.empty()) {
                session_.wake_writer();
                co_return http_tunnel_input{std::move(bytes), false};
            }
            if (auto payload = stream_.pop_datagram()) {
                co_return http_tunnel_input{std::move(*payload), true};
            }
            if (stream_.request_ended()) {
                co_return std::nullopt;
            }
            check();
            co_await signal_.wait();
        }
    }

    [[nodiscard]] task<bool> write_datagram(std::string_view payload);
    [[nodiscard]] task<std::error_code> write_bytes(std::string_view bytes, http_stream_end disposition);
    void abort(duplex_abort_mode mode = duplex_abort_mode::normal) noexcept;

private:
    friend class multiplexed_tunnel_transport_base<http3_tunnel_transport>;

    void require_live() const;
    void wake_writer() noexcept;
    [[nodiscard]] bool receive_ended() const noexcept;

    http3_session& session_;
    http3_stream& stream_;
};

}  // namespace ruvia::detail

#endif
