#include "server/http3/http3_session_internal.h"

#if defined(RUVIA_ENABLE_HTTP3)

#include <algorithm>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#include "context/response_coding_policy.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "transport/tcp/server_socket_stream.h"

namespace ruvia::detail {
namespace {

[[nodiscard]] bool stream_aborted(http3_session& session, http_stream_id stream_id) noexcept {
    const auto* stream = session.find_stream(stream_id);
    return stream == nullptr || stream->aborted();
}

// Waits until acknowledgements free output budget; zero when the stream or
// connection ended first.
[[nodiscard]] task<std::size_t> await_output_budget(http3_session& session, http_stream_id stream_id, multiplexed_stream_signal& signal) {
    std::optional<multiplexed_stream_signal::output_wait_guard> waiting;
    while (!signal.stopped() && !stream_aborted(session, stream_id)) {
        if (const auto available = session.codec().available_output_bytes(stream_id)) {
            co_return available;
        }
        if (!waiting) {
            waiting.emplace(signal);
        }
        co_await signal.wait();
    }
    co_return std::size_t{0};
}

[[nodiscard]] bool http3_stream_ended(http3_session& session, http_stream_id stream_id) noexcept {
    auto* stream = session.find_stream(stream_id);
    if (stream == nullptr || stream->aborted()) {
        return true;
    }
    auto* signal = stream->signal();
    return signal != nullptr && signal->stopped();
}

[[nodiscard]] bool try_submit_http3_whole_body_sync(http3_session& session, http_stream_id stream_id, http_response& response, std::size_t available) {
    if (response.body().size() > available) {
        return false;
    }
    const auto submitted = session.codec().submit_data(stream_id, std::move(response).take_body_bytes(), http_stream_end::end_stream);
    if (submitted.status_ == http_data_submit_status::invalid_message) {
        throw std::length_error("HTTP/3 response exceeds Content-Length");
    }
    if (submitted.status_ == http_data_submit_status::closed) {
        session.reset_stream(stream_id, http3_error_code::internal_error);
        return true;
    }
    session.wake_writer();
    return true;
}

void finish_http3_response_stream(http3_session& session, http_stream_id stream_id) {
    if (session.codec().finish_stream(stream_id) != http_finish_status::accepted) {
        session.reset_stream(stream_id, http3_error_code::internal_error);
    }
    session.wake_writer();
}

struct http3_buffered_response_adapter final {
    http3_session& session_;
    http_stream_id stream_id_;
    bool track_write_{false};
    multiplexed_stream_signal* signal_{nullptr};

    [[nodiscard]] bool stream_ended() const noexcept {
        return http3_stream_ended(session_, stream_id_);
    }
    [[nodiscard]] multiplexed_stream_signal& file_signal() const noexcept {
        return *session_.find_stream(stream_id_)->signal();
    }
    void reset_internal_error() const noexcept {
        session_.reset_stream(stream_id_, http3_error_code::internal_error);
    }
    void on_file_body_start() const noexcept {
        session_.wake_writer();
    }
    [[nodiscard]] task<std::size_t> await_send_capacity() const {
        return await_output_budget(session_, stream_id_, *signal_);
    }
    [[nodiscard]] std::optional<std::size_t> available_send_capacity() const noexcept {
        return session_.codec().available_output_bytes(stream_id_);
    }
    void finish_file_body() const {
        if (stream_ended()) {
            return;
        }
        finish_http3_response_stream(session_, stream_id_);
    }
    [[nodiscard]] bool stream_aborted_before_chunk() const noexcept {
        return false;
    }
    [[nodiscard]] task<http3_data_write_status> write_file_chunk(std::string_view bytes, const shared_bytes* shared) const {
        return write_http3_stream_data(session_, stream_id_, *signal_, bytes, shared);
    }
    [[nodiscard]] static bool file_chunk_written(http3_data_write_status status) noexcept {
        return status == http3_data_write_status::completed;
    }
    [[nodiscard]] std::optional<multiplexed_committed_head> submit_head(const http_response& response, http_buffered_response_write_plan write_plan) {
        const auto head_result = session_.codec().submit_response_head(stream_id_, response, std::move(write_plan), detail::current_http_date_seconds());
        if (!head_result) {
            if (head_result.error() != http_response_head_error::closed) {
                reset_internal_error();
            }
            return std::nullopt;
        }
        auto* stream = session_.find_stream(stream_id_);
        signal_ = stream != nullptr ? stream->signal() : nullptr;
        if (stream == nullptr || signal_ == nullptr) {
            throw std::logic_error("HTTP/3 response written for an undispatched stream");
        }
        stream->mark_response_committed();
        if (track_write_) {
            stream->begin_response_write();
        }
        return multiplexed_committed_head{
            .status_ = head_result->body_plan().response_status(),
            .send_body_ = head_result->send_body(),
        };
    }
    void on_bodyless_committed() const noexcept {
        session_.wake_writer();
    }
    [[nodiscard]] bool try_write_memory_body_sync(http_response& response, std::optional<std::string_view>& remaining_body) const {
        auto* stream = session_.find_stream(stream_id_);
        if (signal_->terminated()) {
            session_.wake_writer();
            return true;
        }
        auto body = response.body();
        if (!body.empty()) {
            if (signal_->stopped() || stream == nullptr || stream->aborted()) {
                session_.wake_writer();
                return true;
            }
            const auto available = session_.codec().available_output_bytes(stream_id_);
            if (available == 0) {
                session_.wake_writer();
                remaining_body = body;
                return false;
            }
            if (try_submit_http3_whole_body_sync(session_, stream_id_, response, available)) {
                return true;
            }
            while (!body.empty()) {
                if (session_.codec().available_output_bytes(stream_id_) == 0) {
                    session_.wake_writer();
                    remaining_body = body;
                    return false;
                }
                if (signal_->stopped() || stream == nullptr || stream->aborted()) {
                    session_.wake_writer();
                    return true;
                }
                const auto submitted = session_.codec().submit_data(stream_id_, body);
                if (submitted.status_ == http_data_submit_status::invalid_message) {
                    throw std::length_error("HTTP/3 response exceeds Content-Length");
                }
                if (submitted.status_ == http_data_submit_status::closed) {
                    session_.wake_writer();
                    return true;
                }
                body.remove_prefix(submitted.consumed_bytes_);
                if (submitted.status_ != http_data_submit_status::complete && !body.empty()) {
                    session_.wake_writer();
                    remaining_body = body;
                    return false;
                }
            }
        }
        finish_http3_response_stream(session_, stream_id_);
        return true;
    }
    [[nodiscard]] task<void> write_memory_body(http_response& response) const {
        const auto body = response.body();
        if (!body.empty() && !signal_->terminated() && !signal_->stopped() && !http3_stream_ended(session_, stream_id_) && try_submit_http3_whole_body_sync(session_, stream_id_, response, session_.codec().available_output_bytes(stream_id_))) {
            co_return;
        }
        session_.wake_writer();
        if (co_await write_http3_stream_data(session_, stream_id_, *signal_, body, response.shared_body()) == http3_data_write_status::completed) {
            finish_http3_response_stream(session_, stream_id_);
        }
    }
};

}  // namespace

http3_request_body_reader::http3_request_body_reader(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal, http_interim_response_output* continue_output) noexcept :
    multiplexed_request_body_reader_base(stream, signal, continue_output),
    session_(session),
    stream_(stream) {}

bool http3_request_body_reader::stream_aborted() const noexcept {
    return stream_.aborted();
}

std::string_view http3_request_body_reader::pop_chunk() noexcept {
    auto& queue = stream_.body_queue();
    // The handler consumed the previous chunk: its credit returns before
    // this reader may suspend with the peer blocked on it.
    if (queue.release_active()) {
        on_credit_returned();
    }
    return queue.pop();
}

void http3_request_body_reader::on_credit_returned() noexcept {
    session_.wake_writer();
}

http3_response_stream_sink::http3_response_stream_sink(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal, http_known_method request_method, worker_codecs& codecs, http_response_coding_selection response_coding, const compression_config* compression, const http_cors_policy* cors) noexcept :
    multiplexed_response_stream_sink_base(stream, signal, request_method, codecs, response_coding, compression, cors),
    session_(session) {}

task<multiplexed_buffered_response_write_result> http3_response_stream_sink::write_response(http_response& response, http_buffered_response_write_plan plan) {
#if defined(_WIN32)
    stream_.writes_ = http3_datagram_writes::start(signal_.worker(), state_.tracker());
    multiplexed_buffered_response_write_result result;
    std::exception_ptr failure;
    try {
        result = co_await session_.writer().write(stream_.id(), response, std::move(plan), &state_);
    } catch (...) {
        failure = std::current_exception();
    }
    // A failed source or submission skips await_response_write(). Stop new
    // submissions and settle the successful prefix before reporting failure.
    if ((failure || result.file_failure_) && stream_.response_write_pending()) {
        co_await settle_aborted_response();
    }
    if (failure) {
        std::rethrow_exception(failure);
    }
    co_return result;
#else
    return session_.writer().write(stream_.id(), response, std::move(plan), &state_);
#endif
}

task<void> http3_response_stream_sink::await_response_write() {
    return settle_response_write(false);
}

task<void> http3_response_stream_sink::settle_aborted_response() {
    return settle_response_write(true);
}

task<void> http3_response_stream_sink::settle_response_write(bool abort_response) {
    const multiplexed_stream_signal::output_wait_guard waiting(signal_);
    while (!abort_response && stream_.response_write_pending() && !signal_.stopped() && !stream_.aborted()) {
        co_await signal_.wait();
    }
    if (stream_.response_write_pending() && !stream_.aborted()) {
        session_.reset_stream(stream_.id(), http3_error_code::internal_error);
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
    throw_if_terminated();
    if (signal_.stopped() || stream_.aborted()) {
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
    }
#if defined(_WIN32)
    if (writes->completion_.completed() != writes->submitted_) {
        throw inbound_transport_error(std::make_error_code(std::errc::io_error), "HTTP/3 response datagram write failed");
    }
#endif
}

task<std::size_t> http3_response_stream_sink::await_send_capacity() {
    const auto available = co_await await_output_budget(session_, stream_.id(), signal_);
    if (available == 0) {
        throw_if_terminated();
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
    }
    co_return available;
}

bool http3_response_stream_sink::stream_aborted() const noexcept {
    return stream_.aborted();
}

void http3_response_stream_sink::wake_writer() noexcept {
    session_.wake_writer();
}

http_response_stream_commit_plan http3_response_stream_sink::submit_streaming_head(http_response&& response, http_response_trailer_intent trailer_intent) {
#if defined(_WIN32)
    stream_.writes_ = http3_datagram_writes::start(signal_.worker(), state_.tracker());
#endif
    const auto head_result = session_.codec().submit_streaming_response_head(stream_.id(), std::move(response), trailer_intent, detail::current_http_date_seconds());
    if (head_result) {
        stream_.begin_response_write();
        return *head_result;
    }
    if (head_result.error() == http_response_head_error::closed) {
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
    }
    throw std::logic_error("HTTP/3 streaming response head submission failed");
}

task<http3_data_write_status> http3_response_stream_sink::write_encoded_data(std::string_view chunk, const shared_bytes* shared) {
    return write_http3_stream_data(session_, stream_.id(), signal_, chunk, shared);
}

void http3_response_stream_sink::check_encoded_data_write(http3_data_write_status status) {
    if (status == http3_data_write_status::completed) {
        return;
    }
    if (status == http3_data_write_status::terminated) {
        throw inbound_transport_error(signal_.terminal_error(), terminated_error_message);
    }
    throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
}

void http3_response_stream_sink::finish_stream_response(const http_response_trailer_section& trailer_section) {
    http_finish_status finished{};
    try {
        finished = session_.codec().finish_response(stream_.id(), trailer_section);
    } catch (...) {
        session_.wake_writer();
        throw;
    }
    session_.wake_writer();
    if (finished == http_finish_status::invalid_message) {
        throw std::invalid_argument("HTTP/3 response ended before its declared Content-Length");
    }
    if (finished != http_finish_status::accepted) {
        throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
    }
}

http3_tunnel_transport::http3_tunnel_transport(http3_session& session, http3_stream& stream, multiplexed_stream_signal& signal) noexcept :
    multiplexed_tunnel_transport_base(signal, stream.body_queue()),
    session_(session),
    stream_(stream) {}

task<bool> http3_tunnel_transport::write_datagram(std::string_view payload) {
    // The QUIC owner checks the negotiated frame size and current path MTU;
    // invalid_state selects reliable capsule fallback without consuming it.
    multiplexed_stream_signal::output_wait_guard deadline(signal_);
    for (;;) {
        require_live();
        const auto result = session_.submit_datagram(stream_.id(), std::as_bytes(std::span(payload.data(), payload.size())));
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

task<std::error_code> http3_tunnel_transport::write_bytes(std::string_view bytes, http_stream_end disposition) {
    const auto result = co_await write_http3_stream_data(session_, stream_.id(), signal_, bytes);
    if (result != http3_data_write_status::completed || signal_.stopped() || stream_.aborted()) {
        co_return signal_.terminated() ? signal_.terminal_error() : std::make_error_code(std::errc::connection_reset);
    }
    if (http_stream_ends(disposition) && session_.codec().finish_stream(stream_.id()) != http_finish_status::accepted) {
        co_return std::make_error_code(std::errc::protocol_error);
    }
    session_.wake_writer();
    co_return std::error_code{};
}

void http3_tunnel_transport::abort(duplex_abort_mode mode) noexcept {
    session_.reset_stream(stream_.id(), mode == duplex_abort_mode::malformed_payload ? http3_error_code::message_error : http3_error_code::request_cancelled);
}

void http3_tunnel_transport::require_live() const {
    if (signal_.stopped() || stream_.aborted()) {
        throw inbound_transport_error(signal_.terminated() ? signal_.terminal_error() : std::make_error_code(std::errc::connection_reset), "HTTP/3 tunnel read");
    }
}

void http3_tunnel_transport::wake_writer() noexcept {
    session_.wake_writer();
}

bool http3_tunnel_transport::receive_ended() const noexcept {
    return stream_.request_ended();
}

task<http3_data_write_status> write_http3_stream_data(http3_session& session, http_stream_id stream_id, multiplexed_stream_signal& signal, std::string_view bytes, const shared_bytes* shared) {
    const multiplexed_stream_signal::output_operation_guard operation(signal);
    while (!bytes.empty()) {
        if (signal.terminated()) {
            co_return http3_data_write_status::terminated;
        }
        auto available = session.codec().available_output_bytes(stream_id);
        if (available == 0) {
            available = co_await await_output_budget(session, stream_id, signal);
            if (available == 0) {
                co_return signal.terminated() ? http3_data_write_status::terminated : http3_data_write_status::stream_aborted;
            }
        } else if (signal.stopped() || stream_aborted(session, stream_id)) {
            co_return signal.terminated() ? http3_data_write_status::terminated : http3_data_write_status::stream_aborted;
        }
        // The codec adopts only complete submissions. Keep the cache owner
        // pinned by each budget-sized slice until QUIC releases its bytes.
        const auto submitted = shared
            ? session.codec().submit_data(stream_id, outbound_bytes(shared->slice(shared->size() - bytes.size(), (std::min)(available, bytes.size()))))
            : session.codec().submit_data(stream_id, bytes);
        if (submitted.status_ == http_data_submit_status::invalid_message) {
            throw std::length_error("HTTP/3 response exceeds Content-Length");
        }
        if (submitted.status_ == http_data_submit_status::closed) {
            // A failed codec resume need not produce a separate reset
            // event. No FIN can complete a pending response in that case.
            session.reset_stream(stream_id, http3_error_code::internal_error);
            co_return signal.terminated() || session.codec().connection_error().has_value() ? http3_data_write_status::terminated : http3_data_write_status::stream_aborted;
        }
        // backpressured keeps the unconsumed suffix for the next budget wait.
        bytes.remove_prefix(submitted.consumed_bytes_);
        session.wake_writer();
    }
    co_return http3_data_write_status::completed;
}

http3_buffered_response_writer::http3_buffered_response_writer(http3_session& session, response_file_io file_io) :
    session_(session),
    file_io_(std::move(file_io)),
    file_reads_(multiplexed_file_read_slots) {}

bool http3_buffered_response_writer::stream_ended(http_stream_id stream_id) noexcept {
    return http3_stream_ended(session_, stream_id);
}

bool http3_buffered_response_writer::try_write_prepared_sync(http_stream_id stream_id, http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status) {
    // The deferred sync suffix is just a view. Keep a large shared body on
    // the owner-aware path before submitting any part of the response.
    if (write_plan.send_body() && response.body().size() > http3_stream_output_bytes && response.shared_body()) {
        return false;
    }
    return try_write_multiplexed_prepared_sync(http3_buffered_response_adapter{session_, stream_id}, response, std::move(write_plan), remaining_body, committed_status);
}

task<multiplexed_buffered_response_write_result> http3_buffered_response_writer::finish_remaining_body(http_stream_id stream_id, std::string_view remaining_body, http_status_code committed_status) {
    auto* stream = session_.find_stream(stream_id);
    auto* signal = stream != nullptr ? stream->signal() : nullptr;
    if (stream == nullptr || signal == nullptr) {
        co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
    }
    if (co_await write_http3_stream_data(session_, stream_id, *signal, remaining_body) == http3_data_write_status::completed) {
        finish_http3_response_stream(session_, stream_id);
    }
    co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
}

task<multiplexed_buffered_response_write_result> http3_buffered_response_writer::write(http_stream_id stream_id, http_response& response, http_buffered_response_write_plan write_plan, response_stream_state* state) {
    return write_multiplexed_buffered_response(http3_buffered_response_adapter{session_, stream_id, state != nullptr}, file_reads_, file_io_, response, std::move(write_plan), state);
}

}  // namespace ruvia::detail

#endif
