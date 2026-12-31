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

#include "fields/http_advertisement_payload.h"
#include "http2/http2_engine.h"
#include "http2/http2_stream_state.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"

namespace ruvia::detail {

namespace {

constexpr std::string_view http2_drain_debug = "connection draining";

}  // namespace

void http2_engine::submit_goaway(std::uint32_t last_stream_id) {
    check_nghttp2(nghttp2_submit_goaway(session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(last_stream_id), NGHTTP2_NO_ERROR, reinterpret_cast<const std::uint8_t*>(http2_drain_debug.data()), http2_drain_debug.size()));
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

std::uint32_t http2_engine::local_setting(nghttp2_settings_id id) const noexcept {
    return nghttp2_session_get_local_settings(session_.get(), id);
}

std::uint32_t http2_engine::peer_setting(nghttp2_settings_id id) const noexcept {
    return nghttp2_session_get_remote_settings(session_.get(), id);
}

void http2_engine::consume_received(std::uint32_t stream_id, std::size_t bytes) {
    if (bytes == 0 || local_connection_state_.fatal_failure() != nullptr) {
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
        if (!stream.message_.received_head()) {
            return;
        }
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
    stream->message_.abort_read();
    progress_.mark_stream(stream_id);
    retire_stream_if_complete(*stream);
    if (notification == close_notification_type::emit_event) {
        events_.push(http_stream_event_access::make<http_stream_closed_event>(http_protocol_version::http2, stream_id, static_cast<std::uint64_t>(error), source_value));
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
    if (!native_id || local_connection_state_.fatal_failure() != nullptr) {
        return nullptr;
    }
    auto* stream = streams_.find(*native_id);
    return stream != nullptr && !stream->is_aborted() ? stream : nullptr;
}

std::optional<http_submit_status> http2_engine::local_request_admission_error() const noexcept {
    if (role_ != http_connection_role::client) {
        return http_submit_status::invalid_state;
    }
    if (!started_) {
        std::terminate();
    }
    if (local_connection_state_.fatal_failure() != nullptr || local_connection_state_.local_draining() || peer_goaway_.has_value() || nghttp2_session_get_next_stream_id(session_.get()) > http2_max_stream_id) {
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
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id || engine.role_ != http_connection_role::client || engine.local_connection_state_.open() == nullptr || *native_id == 0 || *native_id > detail::http2_max_stream_id || ((*native_id & 1U) == 0 && *native_id > engine.highest_peer_stream_id_)) {
        return http_submit_status::invalid_state;
    }
    std::array<char, 32> encoded{};
    const auto size = encode_http_priority(encoded, fields_value);
    if (!size) {
        return http_submit_status::invalid_message;
    }
    if (engine.peer_setting(NGHTTP2_SETTINGS_NO_RFC7540_PRIORITIES) == 0) {
        return http_submit_status::peer_capability_unavailable;
    }
    engine.check_nghttp2(nghttp2_submit_priority_update(engine.session_.get(), NGHTTP2_FLAG_NONE, static_cast<std::int32_t>(*native_id), reinterpret_cast<const std::uint8_t*>(encoded.data()), *size));
    engine.flush_session();
    return http_submit_status::accepted;
}

http_submit_status http2_connection::submit_ping() {
    auto& engine = *impl_;
    if (engine.local_connection_state_.fatal_failure() != nullptr) {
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
    if (engine.local_connection_state_.fatal_failure() != nullptr) {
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
    return (std::min)(active_capacity, engine.streams_.max_streams() - engine.streams_.size());
}

std::size_t http2_connection::pending_data_output_bytes(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http2_stream_id(stream_id);
    return native_id ? impl_->output_.pending_data_bytes(*native_id) : 0;
}

std::optional<http2_send_window_state> http2_connection::send_window_state(http_stream_id stream_id) const noexcept {
    const auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id || engine.local_connection_state_.fatal_failure() != nullptr) {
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
    if (!native_id || engine.local_connection_state_.fatal_failure() != nullptr) {
        return true;
    }
    const auto* stream = engine.streams_.find(*native_id);
    return stream == nullptr || stream->is_aborted();
}

http2_stream_receive_status http2_connection::stream_receive_status(http_stream_id stream_id) const noexcept {
    const auto& engine = *impl_;
    const auto native_id = detail::try_http2_stream_id(stream_id);
    if (!native_id || engine.local_connection_state_.fatal_failure() != nullptr) {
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
    if (engine.local_connection_state_.fatal_failure() != nullptr) {
        return http_submit_status::closed;
    }
    if (engine.local_connection_state_.open() == nullptr) {
        engine.local_connection_state_.mark_local_drain_requested();
        return http_submit_status::accepted;
    }
    if (engine.role_ != http_connection_role::server) {
        engine.begin_final_drain(true);
        engine.flush_session();
        return http_submit_status::accepted;
    }
    const auto stream_budget = engine.local_settings_.max_concurrent_streams_ > detail::http2_max_stream_id / 2 ? detail::http2_max_stream_id : std::uint32_t{2} * engine.local_settings_.max_concurrent_streams_;
    const auto round_trip_limit = engine.last_peer_stream_id_ > detail::http2_max_stream_id - stream_budget ? detail::http2_max_stream_id : engine.last_peer_stream_id_ + stream_budget;
    engine.check_nghttp2(nghttp2_submit_shutdown_notice(engine.session_.get()));
    (void)engine.local_connection_state_.begin_round_trip_drain(detail::http2_max_stream_id, round_trip_limit);
    // Flush GOAWAY before PING: nghttp2 orders queued PINGs ahead of GOAWAY.
    engine.flush_session();
    engine.check_nghttp2(nghttp2_submit_ping(engine.session_.get(), NGHTTP2_FLAG_NONE, reinterpret_cast<const std::uint8_t*>(detail::http2_drain_ping_payload.data())));
    engine.flush_session();
    return http_submit_status::accepted;
}

http_submit_status http2_connection::finish_drain() {
    auto& engine = *impl_;
    if (engine.local_connection_state_.fatal_failure() != nullptr) {
        return http_submit_status::closed;
    }
    if (engine.local_connection_state_.open() != nullptr) {
        engine.begin_final_drain(true);
    } else {
        engine.local_connection_state_.mark_local_drain_requested();
        engine.finish_drain_round_trip();
    }
    engine.flush_session();
    return http_submit_status::accepted;
}

void http2_connection::terminate(http2_error_code error) {
    impl_->fail_connection(error);
    impl_->flush_session();
}

bool http2_connection::local_draining() const noexcept {
    return impl_->local_connection_state_.local_draining();
}

bool http2_connection::peer_draining() const noexcept {
    return impl_->peer_goaway_.has_value();
}

bool http2_connection::draining() const noexcept {
    return impl_->local_connection_state_.local_draining() || impl_->peer_goaway_.has_value();
}

bool http2_connection::drain_final() const noexcept {
    return impl_->local_connection_state_.local_drain_final() || impl_->peer_goaway_.has_value();
}

bool http2_connection::drained() const noexcept {
    return drain_final() && impl_->streams_.size() == 0;
}

std::optional<http2_error_code> http2_connection::connection_error() const noexcept {
    const auto* failure = impl_->local_connection_state_.fatal_failure();
    return failure != nullptr ? std::optional<http2_error_code>(failure->error()) : std::nullopt;
}

}  // namespace ruvia
