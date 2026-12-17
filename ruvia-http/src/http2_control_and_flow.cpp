// HTTP/2 local control frames, graceful drain, flow control, receive credit
// return, and stream lifecycle/query state.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string_view>

#include <nghttp2/nghttp2.h>

#include "http2_engine.h"
#include "http2_stream_state.h"
#include "http_advertisement_payload.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"

namespace ruvia::detail {

namespace {

constexpr std::string_view http2_drain_debug = "connection draining";

}  // namespace

// --- local control frames & graceful drain -----------------------------------

void http2_engine::submit_goaway(std::uint32_t last_stream_id) {
    check_nghttp2(nghttp2_submit_goaway(session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(last_stream_id), NGHTTP2_NO_ERROR, reinterpret_cast<const std::uint8_t*>(http2_drain_debug.data()), http2_drain_debug.size()));
}

http_submit_status http2_engine::begin_drain() {
    // Graceful drain (RFC 9113 §6.8) without a connection error: established
    // streams keep running. A server first advertises 2^31-1 and keeps admitting
    // the streams the client may already have in flight; the final boundary
    // follows the ACK of a PING queued right behind that GOAWAY.
    if (local_connection_state_.fatal_failure() != nullptr) {
        return http_submit_status::closed;
    }
    if (local_connection_state_.open() == nullptr) {
        local_connection_state_.mark_local_drain_requested();
        return http_submit_status::accepted;
    }
    if (role_ != http_connection_role::server) {
        begin_final_drain(true);
        flush_session();
        return http_submit_status::accepted;
    }
    // A client that ignores the first GOAWAY and withholds the ACK still cannot
    // extend the round trip indefinitely: one concurrency window of further
    // streams is admitted, then the boundary becomes final.
    const auto stream_budget = local_settings_.max_concurrent_streams_ > http2_max_stream_id / 2 ? http2_max_stream_id : std::uint32_t{2} * local_settings_.max_concurrent_streams_;
    const auto round_trip_limit = last_peer_stream_id_ > http2_max_stream_id - stream_budget ? http2_max_stream_id : last_peer_stream_id_ + stream_budget;
    // nghttp2's shutdown notice is the 2^31-1 GOAWAY that, unlike a final
    // GOAWAY, leaves new peer streams admitted and input read while no stream
    // is active.
    check_nghttp2(nghttp2_submit_shutdown_notice(session_.get()));
    (void)local_connection_state_.begin_round_trip_drain(http2_max_stream_id, round_trip_limit);
    // The PING's ACK proves the peer read the GOAWAY only if the PING follows
    // it on the wire. nghttp2 sends a queued PING ahead of a queued GOAWAY, so
    // the GOAWAY is drained first.
    flush_session();
    check_nghttp2(nghttp2_submit_ping(session_.get(), NGHTTP2_FLAG_NONE, reinterpret_cast<const std::uint8_t*>(http2_drain_ping_payload.data())));
    flush_session();
    return http_submit_status::accepted;
}

http_submit_status http2_engine::finish_drain() {
    if (local_connection_state_.fatal_failure() != nullptr) {
        return http_submit_status::closed;
    }
    if (local_connection_state_.open() != nullptr) {
        begin_final_drain(true);
    } else {
        local_connection_state_.mark_local_drain_requested();
        finish_drain_round_trip();
    }
    flush_session();
    return http_submit_status::accepted;
}

void http2_engine::begin_final_drain(bool locally_initiated) {
    if (local_connection_state_.open() == nullptr) {
        return;
    }
    submit_goaway(last_peer_stream_id_);
    (void)local_connection_state_.begin_graceful_drain(last_peer_stream_id_, locally_initiated);
}

void http2_engine::finish_drain_round_trip() {
    const auto* drain = local_connection_state_.graceful_drain();
    if (drain == nullptr || !drain->awaiting_round_trip()) {
        return;
    }
    submit_goaway(last_peer_stream_id_);
    (void)local_connection_state_.finish_round_trip_drain(last_peer_stream_id_);
}

void http2_engine::terminate(http2_error_code error) {
    // The same terminal path as a detected connection error: GOAWAY(error)
    // names the last peer stream nghttp2 processed (RFC 9113 section 6.8).
    fail_connection(error);
    flush_session();
}

http_submit_status http2_engine::submit_ping() {
    if (local_connection_state_.fatal_failure() != nullptr) {
        return http_submit_status::closed;
    }
    if (liveness_ping_outstanding_) {
        return http_submit_status::accepted;
    }
    check_nghttp2(nghttp2_submit_ping(session_.get(), NGHTTP2_FLAG_NONE, reinterpret_cast<const std::uint8_t*>(http2_liveness_ping_payload.data())));
    liveness_ping_outstanding_ = true;
    flush_session();
    return http_submit_status::accepted;
}

http_submit_status http2_engine::submit_max_concurrent_streams(std::uint32_t limit) {
    if (local_connection_state_.fatal_failure() != nullptr) {
        return http_submit_status::closed;
    }
    if (limit > local_settings_.max_concurrent_streams_) {
        return http_submit_status::invalid_message;
    }
    const nghttp2_settings_entry entry{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, limit};
    check_nghttp2(nghttp2_submit_settings(session_.get(), NGHTTP2_FLAG_NONE, &entry, 1));
    flush_session();
    return http_submit_status::accepted;
}

http_submit_status http2_engine::submit_priority_update(std::uint32_t stream_id, http_priority_fields fields_value) {
    if (role_ != http_connection_role::client || local_connection_state_.open() == nullptr || stream_id == 0 || stream_id > http2_max_stream_id || ((stream_id & 1U) == 0 && stream_id > highest_peer_stream_id_)) {
        return http_submit_status::invalid_state;
    }
    std::array<char, 32> encoded{};
    const auto size = encode_http_priority(encoded, fields_value);
    if (!size) {
        return http_submit_status::invalid_message;
    }
    // nghttp2 sends PRIORITY_UPDATE only to a peer that advertised
    // SETTINGS_NO_RFC7540_PRIORITIES=1 (RFC 9218 §2.1).
    if (peer_setting(NGHTTP2_SETTINGS_NO_RFC7540_PRIORITIES) == 0) {
        return http_submit_status::peer_capability_unavailable;
    }
    check_nghttp2(nghttp2_submit_priority_update(session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(stream_id), reinterpret_cast<const std::uint8_t*>(encoded.data()), *size));
    flush_session();
    return http_submit_status::accepted;
}

std::uint32_t http2_engine::peer_setting(nghttp2_settings_id id) const noexcept {
    return nghttp2_session_get_remote_settings(session_.get(), id);
}

// --- flow control & send window ----------------------------------------------

void http2_engine::consume_received(std::uint32_t stream_id, std::size_t bytes) {
    if (bytes == 0 || local_connection_state_.fatal_failure() != nullptr) {
        return;
    }
    check_nghttp2(nghttp2_session_consume(session_.get(), static_cast<std::int32_t>(stream_id), bytes));
}

std::size_t http2_engine::pending_data_output_bytes(std::uint32_t stream_id) const noexcept {
    return output_.pending_data_bytes(stream_id);
}

std::optional<http2_send_window_state> http2_engine::send_window_state(std::uint32_t stream_id) const noexcept {
    if (local_connection_state_.fatal_failure() != nullptr) {
        return std::nullopt;
    }
    const auto* stream = streams_.find(stream_id);
    if (stream == nullptr || stream->closed()) {
        return std::nullopt;
    }
    const auto window = native_send_window(stream_id);
    if (window.stream_window_ < 0 && nghttp2_session_find_stream(session_.get(), static_cast<std::int32_t>(stream_id)) == nullptr) {
        return std::nullopt;
    }
    return window;
}

http2_send_window_state http2_engine::native_send_window(std::uint32_t stream_id) const noexcept {
    const auto stream_window = nghttp2_session_get_stream_remote_window_size(session_.get(), static_cast<std::int32_t>(stream_id));
    const auto connection_window = nghttp2_session_get_remote_window_size(session_.get());
    return http2_send_window_state{
        .connection_window_ = connection_window,
        .stream_window_ = stream_window,
        .available_ = static_cast<std::uint32_t>((std::max)(0, (std::min)(connection_window, stream_window))),
    };
}

bool http2_engine::stream_aborted(std::uint32_t stream_id) const noexcept {
    if (local_connection_state_.fatal_failure() != nullptr) {
        return true;
    }
    const auto* stream = streams_.find(stream_id);
    return stream == nullptr || stream->is_aborted();
}

// --- receive credit & stream retirement --------------------------------------

void http2_engine::return_credit(void* context, http_stream_id stream_id, std::size_t bytes) noexcept {
    auto& engine = *static_cast<http2_engine*>(context);
    // Only native stream IDs can issue credit, but a merge can exceed
    // the width of a single window update.
    while (bytes != 0) {
        const auto chunk = static_cast<std::uint32_t>(bytes < UINT32_MAX ? bytes : UINT32_MAX);
        engine.return_received_data(static_cast<std::uint32_t>(stream_id), chunk);
        bytes -= chunk;
    }
}

void http2_engine::return_received_data(std::uint32_t stream_id, std::uint32_t bytes) noexcept {
    auto* stream = streams_.find(stream_id);
    if (stream == nullptr || !stream->take_window_debt(bytes)) {
        return;
    }
    // The credit is consumed exactly once even if nghttp2 cannot queue the
    // update. Closing already released the slot and counted the response.
    if (stream->window_debt() == 0 && stream->closed() && !stream->owner_reset_pending()) {
        streams_.remove(stream_id);
    }
    try {
        consume_received(stream_id, bytes);
    } catch (...) {
        fail_connection(http2_error_code::internal_error);
    }
    flush_output();
}

void http2_engine::flush_output() noexcept {
    try {
        flush_session();
        // NOLINTNEXTLINE(bugprone-empty-catch)
    } catch (...) {
    }
}

// --- stream records & lifecycle ----------------------------------------------

void http2_engine::retire_stream_if_complete(http2_stream_state& stream) noexcept {
    if (!stream.closed()) {
        return;
    }
    if (stream.release_peer_concurrency_slot()) {
        --active_local_request_streams_;
    }
    // A local FIN may cross a response HEADERS bearing END_STREAM. The
    // CONTINUATION decoder still borrows this record until END_HEADERS.
    if (stream.remote_head_pending()) {
        return;
    }
    if (!stream.is_aborted()) {
        abuse_budgets_.refund_completed_stream();
    }
    if (stream.window_debt() == 0 && !stream.owner_reset_pending()) {
        streams_.remove(stream.id());
    }
}

bool http2_engine::close_stream(http2_stream_state* stream, http_stream_close_source source_value, http2_error_code error, close_notification_type notification) {
    if (stream == nullptr || stream->is_aborted()) {
        return false;
    }
    if (header_block_.has_value() && header_block_->stream_ == stream) {
        header_block_.reset();
    }
    const auto stream_id = stream->id();
    stream->abort();
    progress_.mark_stream(stream_id);
    // Release the concurrency slot now; outstanding DATA credit (or a pending
    // owner RST_STREAM flush) keeps the aborted record alive until completed.
    retire_stream_if_complete(*stream);
    if (notification == close_notification_type::emit_event) {
        events_.push(http_stream_event_access::make<http_stream_closed_event>(stream_id, static_cast<std::uint64_t>(error), source_value));
    }
    return true;
}

void http2_engine::submit_owner_reset(http2_stream_state* stream, std::uint32_t stream_id, http2_error_code error) {
    if (nghttp2_session_find_stream(session_.get(), static_cast<std::int32_t>(stream_id)) == nullptr) {
        return;
    }
    if (stream != nullptr) {
        stream->mark_owner_reset_pending();
    } else {
        owner_reset_promised_stream_id_ = stream_id;
    }
    check_nghttp2(nghttp2_submit_rst_stream(session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(stream_id), static_cast<std::uint32_t>(error)));
}

void http2_engine::reset_stream_for_peer_error(std::uint32_t stream_id, http2_error_code error) {
    check_nghttp2(nghttp2_submit_rst_stream(session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(stream_id), static_cast<std::uint32_t>(error)));
    (void)close_stream(streams_.find(stream_id), http_stream_close_source::local, error);
}

http2_stream_state* http2_engine::find_outbound_stream(std::uint32_t stream_id) noexcept {
    if (local_connection_state_.fatal_failure() != nullptr) {
        return nullptr;
    }
    auto* stream = streams_.find(stream_id);
    return stream != nullptr && !stream->is_aborted() ? stream : nullptr;
}

std::optional<http_submit_status> http2_engine::local_request_admission_error() const noexcept {
    if (role_ != http_connection_role::client) {
        return http_submit_status::invalid_state;
    }
    if (!started_) {
        std::terminate();
    }
    if (local_connection_state_.fatal_failure() != nullptr || draining() || nghttp2_session_get_next_stream_id(session_.get()) > http2_max_stream_id) {
        return http_submit_status::closed;
    }
    if (active_local_request_streams_ >= peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)) {
        return http_submit_status::peer_stream_limit_reached;
    }
    return std::nullopt;
}

std::size_t http2_engine::available_local_request_streams(std::size_t local_limit) const noexcept {
    if (local_request_admission_error().has_value()) {
        return 0;
    }
    auto limit = (std::min)(local_limit, static_cast<std::size_t>(local_settings_.max_concurrent_streams_));
    limit = (std::min)(limit, static_cast<std::size_t>(peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)));
    const auto active_capacity = limit > active_local_request_streams_ ? limit - active_local_request_streams_ : 0;
    // Closed streams with outstanding DATA credit still occupy stream records.
    return (std::min)(active_capacity, streams_.max_streams() - streams_.size());
}

bool http2_engine::websocket_connect_ready(std::uint32_t stream_id) const noexcept {
    const auto* stream = streams_.find(stream_id);
    return stream != nullptr && stream->websocket_connect_ready();
}

http2_stream_receive_status http2_engine::stream_receive_status(std::uint32_t stream_id) const noexcept {
    if (local_connection_state_.fatal_failure() != nullptr) {
        return http2_stream_receive_status::closed;
    }
    const auto* current = streams_.find(stream_id);
    if (current == nullptr || current->is_aborted()) {
        return http2_stream_receive_status::closed;
    }
    return current->peer_half_closed() ? http2_stream_receive_status::ended : http2_stream_receive_status::open;
}

}  // namespace ruvia::detail

namespace ruvia {

http_submit_status http2_connection::submit_priority_update(http_stream_id stream_id, http_priority_fields fields_value) {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::invalid_state;
    }
    return impl_->submit_priority_update(*native_id, fields_value);
}

http_submit_status http2_connection::submit_ping() {
    return impl_->submit_ping();
}

http_submit_status http2_connection::submit_max_concurrent_streams(std::uint32_t limit) {
    return impl_->submit_max_concurrent_streams(limit);
}

std::size_t http2_connection::available_request_streams(std::size_t local_limit) const noexcept {
    return impl_->available_local_request_streams(local_limit);
}

std::size_t http2_connection::pending_data_output_bytes(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return native_id ? impl_->pending_data_output_bytes(*native_id) : 0;
}

std::optional<http2_send_window_state> http2_connection::send_window_state(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return native_id ? impl_->send_window_state(*native_id) : std::nullopt;
}

bool http2_connection::stream_aborted(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return !native_id || impl_->stream_aborted(*native_id);
}

http2_stream_receive_status http2_connection::stream_receive_status(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return native_id ? impl_->stream_receive_status(*native_id) : http2_stream_receive_status::closed;
}

http_submit_status http2_connection::begin_drain() {
    return impl_->begin_drain();
}

http_submit_status http2_connection::finish_drain() {
    return impl_->finish_drain();
}

void http2_connection::terminate(http2_error_code error) {
    impl_->terminate(error);
}

bool http2_connection::local_draining() const noexcept {
    return impl_->local_draining();
}

bool http2_connection::peer_draining() const noexcept {
    return impl_->peer_draining();
}

bool http2_connection::draining() const noexcept {
    return impl_->draining();
}

bool http2_connection::drain_final() const noexcept {
    return impl_->drain_final();
}

bool http2_connection::drained() const noexcept {
    return impl_->drained();
}

std::optional<http2_error_code> http2_connection::connection_error() const noexcept {
    return impl_->connection_error();
}

}  // namespace ruvia
