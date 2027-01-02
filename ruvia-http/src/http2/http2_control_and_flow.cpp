// HTTP/2 local control frames, graceful drain, flow control, receive credit
// return, and stream lifecycle/query state.

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>

#include <nghttp2/nghttp2.h>

#include "fields/http_advertisement_payload.h"
#include "http2/http2_engine.h"
#include "http2/http2_stream_state.h"
#include "ruvia/detail/http_priority_text.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"

namespace ruvia::detail {

namespace {

constexpr std::string_view http2_drain_debug = "connection draining";

}  // namespace

void http2_engine::submit_final_goaway() {
    if (drain_.final_goaway_submitted()) {
        return;
    }
    if (role_ == http_connection_role::client && enable_push_) {
        // GOAWAY prevents opening even an already promised stream (§§5.1,
        // 6.8). Cancel reservations before the cutoff, but let pushes whose
        // first HEADERS has arrived finish normally.
        if (header_block_ && header_block_->promised_stream_id_ != 0) {
            cancel_push_promise_on(header_block_->associated_stream_id_);
        }
        streams_.for_each([this](http2_stream_state& stream) {
            if (stream.push_reservation() == http2_push_reservation::remote && !stream.is_aborted()) {
                submit_owner_reset(&stream, stream.id(), http2_error_code::cancel);
            }
        });
    }
    check_nghttp2(nghttp2_submit_goaway(session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(last_peer_stream_id_), NGHTTP2_NO_ERROR, reinterpret_cast<const std::uint8_t*>(http2_drain_debug.data()), http2_drain_debug.size()));
    drain_.mark_final_submitted();
}

std::uint32_t http2_engine::local_setting(nghttp2_settings_id id) const noexcept {
    return nghttp2_session_get_local_settings(session_.get(), id);
}

std::uint32_t http2_engine::peer_setting(nghttp2_settings_id id) const noexcept {
    return nghttp2_session_get_remote_settings(session_.get(), id);
}

void http2_engine::consume_received(std::uint32_t stream_id, std::size_t bytes) {
    if (bytes == 0 || connection_error_) {
        return;
    }
    check_nghttp2(nghttp2_session_consume(session_.get(), static_cast<std::int32_t>(stream_id), bytes));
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

void http2_engine::return_credit(void* context, http_stream_id stream_id, std::size_t bytes) noexcept {
    auto& engine = *static_cast<http2_engine*>(context);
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
    if (stream->window_debt() == 0 && stream->closed() && !stream->owner_reset_pending()) {
        streams_.remove(stream_id);
    }
    if (connection_error_) {
        return;
    }
    try {
        consume_received(stream_id, bytes);
        flush_session();
    } catch (...) {
        // Credit destruction cannot throw or re-enter a failed session.
        record_failure(http2_error_code::internal_error);
    }
}

void http2_engine::flush_output() noexcept {
    try {
        flush_session();
        // NOLINTNEXTLINE(bugprone-empty-catch)
    } catch (...) {
    }
}

void http2_engine::retire_stream_if_complete(http2_stream_state& stream) noexcept {
    if (!stream.closed()) {
        return;
    }
    if (stream.release_peer_concurrency_slot()) {
        --active_local_request_streams_;
    }
    if (stream.release_local_concurrency_slot()) {
        --active_peer_request_streams_;
    }
    if (!stream.is_aborted()) {
        reset_budget_.refund_completed_stream();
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
    stream->message_.abort_read();
    progress_.mark_stream(stream_id);
    retire_stream_if_complete(*stream);
    if (notification == close_notification_type::emit_event) {
        events_.push(http_stream_event_access::make<http2_event::stream_closed_type>(stream_id, error, source_value));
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

http2_stream_state* http2_engine::find_outbound_stream(http_stream_id stream_id) noexcept {
    const auto native_id = try_http2_stream_id(stream_id);
    if (!native_id || connection_error_) {
        return nullptr;
    }
    auto* stream = streams_.find(*native_id);
    // Outstanding receive credit retains storage, not an outbound stream
    // after both END_STREAMs (RFC 9113 §5.1).
    return stream != nullptr && !stream->closed() ? stream : nullptr;
}

bool http2_engine::priority_limit_allows(std::size_t idle) {
    // RFC 9218 §7.1: a reduction can leave even an update to an active
    // request above the combined active and prioritized-idle limit.
    if (role_ == http_connection_role::client) {
        return idle + active_local_request_streams_ <= peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS);
    }
    const auto used = idle + active_peer_request_streams_;
    if (used > local_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)) {
        fail_connection(http2_error_code::protocol_error);
        return false;
    }
    // Before ACK, only decline to store new idle entries above the pending limit.
    return idle == idle_priorities_.size() || used <= pending_local_max_concurrent_streams_;
}

bool http2_engine::remember_idle_priority(std::uint32_t id, http_priority_fields fields) {
    const auto entry = std::ranges::lower_bound(idle_priorities_, id, std::ranges::greater{}, &idle_priority_entry::stream_id_);
    const bool existing = entry != idle_priorities_.end() && entry->stream_id_ == id;
    if (!priority_limit_allows(idle_priorities_.size() + static_cast<std::size_t>(!existing))) {
        return false;
    }
    if (existing) {
        entry->fields_ = fields;
    } else {
        idle_priorities_.insert(entry, {id, fields});
    }
    return true;
}

std::optional<http_submit_status> http2_engine::local_request_admission_error() const noexcept {
    if (role_ != http_connection_role::client) {
        return http_submit_status::invalid_state;
    }
    if (connection_error_ || drain_.draining() || nghttp2_session_get_next_stream_id(session_.get()) > http2_max_stream_id) {
        return http_submit_status::closed;
    }
    if (active_local_request_streams_ >= peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)) {
        return http_submit_status::peer_stream_limit_reached;
    }
    return std::nullopt;
}

}  // namespace ruvia::detail

namespace ruvia {

http_submit_status http2_connection::submit_priority_update(http_stream_id stream_id, http_priority_fields fields_value) {
    auto& engine = *impl_;
    if (engine.connection_error_) {
        return http_submit_status::closed;
    }
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id || engine.role_ != http_connection_role::client || engine.drain_.draining() || *native_id == 0) {
        return http_submit_status::invalid_state;
    }
    const bool push = (*native_id & 1U) == 0;
    if (push && *native_id > engine.highest_peer_stream_id_) {
        return http_submit_status::invalid_state;
    }
    if (!engine.peer_settings_ || !engine.peer_settings_->no_rfc7540_priorities_) {
        return http_submit_status::peer_capability_unavailable;
    }
    // RFC 9218 §7.1: only requests may be prioritized before opening.
    // After END_STREAM there is no response left to schedule, even when
    // the upload is still open or receive credit keeps the stream alive.
    const bool idle_request = !push && *native_id >= nghttp2_session_get_next_stream_id(engine.session_.get());
    if (!idle_request) {
        const auto* stream = engine.streams_.find(*native_id);
        if (stream == nullptr || stream->is_aborted() || stream->peer_half_closed()) {
            return http_submit_status::closed;
        }
        if (!push && !engine.priority_limit_allows(engine.idle_priorities_.size())) {
            return http_submit_status::peer_stream_limit_reached;
        }
    } else if (!engine.remember_idle_priority(*native_id, fields_value)) {
        return http_submit_status::peer_stream_limit_reached;
    }
    const auto encoded = detail::http_priority_text(fields_value);
    engine.check_nghttp2(nghttp2_submit_priority_update(engine.session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(*native_id), reinterpret_cast<const std::uint8_t*>(encoded.data()), encoded.size()));
    engine.flush_session();
    return http_submit_status::accepted;
}

http_submit_status http2_connection::submit_ping() {
    auto& engine = *impl_;
    if (engine.connection_error_) {
        return http_submit_status::closed;
    }
    if (engine.liveness_ping_outstanding_) {
        return http_submit_status::accepted;
    }
    engine.check_nghttp2(nghttp2_submit_ping(engine.session_.get(), NGHTTP2_FLAG_NONE, reinterpret_cast<const std::uint8_t*>(detail::http2_liveness_ping_payload.data())));
    engine.liveness_ping_outstanding_ = true;
    engine.flush_session();
    return http_submit_status::accepted;
}

http_submit_status http2_connection::submit_max_concurrent_streams(std::uint32_t limit) {
    auto& engine = *impl_;
    if (engine.connection_error_) {
        return http_submit_status::closed;
    }
    if (limit > engine.local_settings_.max_concurrent_streams_) {
        return http_submit_status::invalid_message;
    }
    const nghttp2_settings_entry entry{NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, limit};
    engine.check_nghttp2(nghttp2_submit_settings(engine.session_.get(), NGHTTP2_FLAG_NONE, &entry, 1));
    engine.pending_local_max_concurrent_streams_ = limit;
    engine.flush_session();
    return http_submit_status::accepted;
}

std::size_t http2_connection::available_request_streams(std::size_t local_limit) const noexcept {
    const auto& engine = *impl_;
    if (engine.local_request_admission_error().has_value()) {
        return 0;
    }
    auto limit = (std::min)(local_limit, static_cast<std::size_t>(engine.local_settings_.max_concurrent_streams_));
    limit = (std::min)(limit, static_cast<std::size_t>(engine.peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS)));
    const auto active_capacity = limit > engine.active_local_request_streams_ ? limit - engine.active_local_request_streams_ : 0;
    const auto remaining_ids = (detail::http2_max_stream_id - nghttp2_session_get_next_stream_id(engine.session_.get())) / 2U + 1U;
    return (std::min)({active_capacity, engine.streams_.max_streams() - engine.streams_.size(), std::size_t{remaining_ids}});
}

std::size_t http2_connection::pending_data_output_bytes(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return native_id ? impl_->output_.pending_data_bytes(*native_id) : 0;
}

std::optional<http2_send_window_state> http2_connection::send_window_state(http_stream_id stream_id) const noexcept {
    const auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id || engine.connection_error_) {
        return std::nullopt;
    }
    const auto* stream = engine.streams_.find(*native_id);
    if (stream == nullptr || stream->closed()) {
        return std::nullopt;
    }
    const auto window = engine.native_send_window(*native_id);
    if (window.stream_window_ < 0 && nghttp2_session_find_stream(engine.session_.get(), static_cast<std::int32_t>(*native_id)) == nullptr) {
        return std::nullopt;
    }
    return window;
}

bool http2_connection::stream_aborted(http_stream_id stream_id) const noexcept {
    const auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id || engine.connection_error_) {
        return true;
    }
    const auto* stream = engine.streams_.find(*native_id);
    return stream == nullptr || stream->is_aborted();
}

http2_stream_receive_status http2_connection::stream_receive_status(http_stream_id stream_id) const noexcept {
    const auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id || engine.connection_error_) {
        return http2_stream_receive_status::closed;
    }
    const auto* current = engine.streams_.find(*native_id);
    if (current == nullptr || current->is_aborted()) {
        return http2_stream_receive_status::closed;
    }
    return current->peer_half_closed() ? http2_stream_receive_status::ended : http2_stream_receive_status::open;
}

http_submit_status http2_connection::begin_drain() {
    auto& engine = *impl_;
    if (engine.connection_error_) {
        return http_submit_status::closed;
    }
    if (engine.role_ == http_connection_role::client || engine.drain_.peer_draining()) {
        return finish_drain();
    }
    if (engine.drain_.local_draining()) {
        return http_submit_status::accepted;
    }
    engine.check_nghttp2(nghttp2_submit_shutdown_notice(engine.session_.get()));
    engine.drain_.mark_local_draining();
    const auto limit = engine.last_peer_stream_id_ + std::uint64_t{2} * engine.local_settings_.max_concurrent_streams_;
    engine.round_trip_stream_limit_ = static_cast<std::uint32_t>((std::min<std::uint64_t>)(limit, detail::http2_max_stream_id));
    // Flush GOAWAY before PING: nghttp2 orders queued PINGs ahead of GOAWAY.
    engine.flush_session();
    engine.check_nghttp2(nghttp2_submit_ping(engine.session_.get(), NGHTTP2_FLAG_NONE, reinterpret_cast<const std::uint8_t*>(detail::http2_drain_ping_payload.data())));
    engine.flush_session();
    return http_submit_status::accepted;
}

http_submit_status http2_connection::finish_drain() {
    auto& engine = *impl_;
    if (engine.connection_error_) {
        return http_submit_status::closed;
    }
    engine.submit_final_goaway();
    engine.drain_.mark_local_draining();
    engine.flush_session();
    return http_submit_status::accepted;
}

void http2_connection::terminate(http2_error_code error) {
    if (!impl_->connection_error_) {
        impl_->fail_connection(error);
        impl_->flush_session();
    }
}

bool http2_connection::local_draining() const noexcept {
    return impl_->drain_.local_draining();
}

bool http2_connection::peer_draining() const noexcept {
    return impl_->drain_.peer_draining();
}

bool http2_connection::draining() const noexcept {
    return impl_->drain_.draining();
}

bool http2_connection::drain_final() const noexcept {
    return impl_->drain_.drain_final();
}

bool http2_connection::drained() const noexcept {
    return !impl_->connection_error_ && drain_final() && impl_->streams_.size() == 0;
}

std::optional<http2_error_code> http2_connection::connection_error() const noexcept {
    return impl_->connection_error_;
}

}  // namespace ruvia
