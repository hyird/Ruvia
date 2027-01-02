#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nghttp3/nghttp3.h>

#include "fields/http_field_text.h"
#include "fields/http_field_validation.h"
#include "http3/http3_connection_impl.h"
#include "message/http_message_access.h"
#include "message/http_message_framing_fields.h"
#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_binary_stream.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_status.h"

namespace ruvia {

namespace {

[[nodiscard]] std::string_view rcbuf_view(nghttp3_rcbuf* buffer) noexcept {
    const auto value = nghttp3_rcbuf_get_buf(buffer);
    return {reinterpret_cast<const char*>(value.base), value.len};
}

}  // namespace

void http3_connection::impl::reject_received_message(stream_state& stream, http3_error_code error, bool fin) {
    if (stream.message_.read_aborted()) {
        return;
    }
    const auto id = stream.id_;
    // A malformed response can still abort a sent FIN, but never reset a
    // direction already abandoned after STOP_SENDING (RFC 9000 §3.1).
    const bool reset = error == http3_error_code::message_error ? !stream.write_aborted() : stream.write_open_on_transport();
    progress_.mark_stream(static_cast<http_stream_id>(id));
    stream.note_abort(http_stream_close_source::local);
    if (error == http3_error_code::request_cancelled) {
        stream.disposition_ = stream_disposition::cancelled_request;
    } else if (error == http3_error_code::request_rejected) {
        stream.disposition_ = stream_disposition::rejected_request;
    } else if (error == http3_error_code::request_incomplete) {
        stream.disposition_ = stream_disposition::incomplete_request;
    } else {
        stream.disposition_ = error == http3_error_code::datagram_error ? stream_disposition::rejected_datagram : stream_disposition::rejected_message;
    }
    if (fin) {
        // After FIN neither STOP_SENDING nor a QPACK stream cancellation is needed.
        mark_stream_read_aborted(stream);
        if (reset) {
            abort_stream(stream, {.write_ = true});
        }
    } else {
        abort_stream(stream, {.read_ = true, .write_ = reset});
        // QPACK can resume after QUIC delivered FIN. Cancel decoder work,
        // but the receive half can no longer send STOP_SENDING (RFC 9000 §19.5).
        if (!received_fin(id, &stream)) {
            publish_action(id, http3_transport_action::stop_sending, error, http3_transport_action_origin::local);
        }
    }
    if (reset) {
        publish_action(id, http3_transport_action::reset_stream, error, http3_transport_action_origin::local);
    }
}

// RFC 9114 §§4.1.1, 5.2: retain evidence per request for rejection and
// across stream retirement for the connection-wide GOAWAY cutoff.
void http3_connection::impl::note_response(stream_state& stream) noexcept {
    if (!stream.response_started_) {
        stream.response_started_ = true;
        highest_response_id_ = (std::max)(highest_response_id_, stream.id_);
    }
}

void http3_connection::impl::report_unprocessed(stream_state& stream) {
    stream.disposition_ = stream_disposition::unprocessed;
    const auto public_id = static_cast<http_stream_id>(stream.id_);
    progress_.mark_stream(public_id);
    // A FIN can leave QPACK work to cancel, but no stream data to stop
    // (RFC 9000 §19.5, RFC 9204 §2.2.2.2).
    const bool stop_sending = stream.read_open_on_transport();
    const stream_halves remaining{.read_ = stream.message_.read_open(), .write_ = stream.write_open_on_transport()};
    if (remaining.read_ || remaining.write_) {
        abort_stream(stream, remaining);
    }
    events_.push(detail::http_stream_event_access::make<http_stream_request_unprocessed_event>(public_id));
    if (stop_sending) {
        publish_action(stream.id_, http3_transport_action::stop_sending, http3_error_code::request_cancelled, http3_transport_action_origin::local);
    }
    if (remaining.write_) {
        publish_action(stream.id_, http3_transport_action::reset_stream, http3_error_code::request_cancelled, http3_transport_action_origin::local);
    }
}

int http3_connection::impl::recv_settings_callback(nghttp3_conn*, const nghttp3_proto_settings* settings, void* user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    self.progress_.mark_wake_all();
    // nghttp3 uses the largest legal varint for both omission and an
    // explicit maximum. Only omission restores the unlimited default.
    const auto field_limit = self.raw_header_inspector_.field_limit_present() ? settings->max_field_section_size : UINT64_MAX;
    if (self.remembered_settings_) {
        const auto& remembered = *self.remembered_settings_;
        // RFC 9204 §3.2.3: a nonzero 0-RTT capacity must be repeated exactly.
        // nghttp3 reports zero for an omitted capacity.
        if (remembered.qpack_max_dtable_capacity_ != 0 && settings->qpack_max_dtable_capacity != remembered.qpack_max_dtable_capacity_) {
            (void)self.fail(http3_error_code::qpack_decoder_stream_error);
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        // RFC 9114 §7.2.4.2 also prohibits omitting a remembered non-default.
        const bool omitted_limit = field_limit == UINT64_MAX && remembered.max_field_section_size_ != UINT64_MAX;
        if ((remembered.enable_connect_protocol_ && !settings->enable_connect_protocol) || (remembered.h3_datagram_ && !settings->h3_datagram) || omitted_limit || field_limit < remembered.max_field_section_size_ || settings->qpack_blocked_streams < remembered.qpack_blocked_streams_) {
            (void)self.fail(http3_error_code::settings_error);
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }
    // RFC 9297 §2.1.1: validate the sender's opt-in even when its
    // DATAGRAM overtook the control stream. A 0-RTT downgrade takes precedence.
    if (self.datagram_before_settings_ && !settings->h3_datagram) {
        (void)self.fail(http3_error_code::datagram_error);
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    self.peer_settings_ = http3_wire_settings{settings->enable_connect_protocol != 0, settings->h3_datagram != 0, field_limit, settings->qpack_max_dtable_capacity, settings->qpack_blocked_streams};
    return 0;
}

int http3_connection::impl::recv_data_callback(nghttp3_conn*, std::int64_t stream_id, const std::uint8_t* data, std::size_t size, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        if (size != 0) {
            ++self.received_stream_progress_;
        }
        auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        const auto public_stream_id = static_cast<http_stream_id>(stream_id);
        if (stream == nullptr || stream->message_.read_aborted()) {
            self.events_.push(http3_deferred_consume_event(public_stream_id, size));
            return;
        }
        const auto delivery = stream->message_.receive_data(size);
        if (!delivery) {
            if (delivery.error() != detail::binary_data_rejection::discard) {
                self.reject_received_message(*stream);
            }
            self.events_.push(http3_deferred_consume_event(public_stream_id, size));
            return;
        }
        // DATA delivered while reading the QPACK encoder stream comes from
        // nghttp3's buffered request input, which it frees before returning.
        const bool own_payload = self.own_data_events_ || self.input_.id_ != stream_id;
        self.events_.push_data(detail::http_stream_event_access::make<http_stream_data_event>(public_stream_id, *delivery, byte_view(reinterpret_cast<const std::byte*>(data), size), own_payload, *self.credit_ledger_));
    });
}

int http3_connection::impl::deferred_consume_callback(nghttp3_conn*, std::int64_t stream_id, std::size_t bytes, void* user_data, void*) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        self.events_.push(http3_deferred_consume_event(static_cast<http_stream_id>(stream_id), bytes));
    });
}

int http3_connection::impl::begin_section(std::int64_t stream_id, stream_state* stream, http_field_section kind) noexcept {
    return callback_guard(*this, [&] {
        // Client requests already bind the stream at submission. On the
        // server the first section establishes it for all later callbacks.
        if (stream == nullptr) {
            stream = &ensure_stream(stream_id);
            if (nghttp3_conn_set_stream_user_data(connection_.get(), stream_id, stream) != 0) {
                throw std::logic_error("failed to bind nghttp3 stream state");
            }
        }
        if (stream->decoding_section_) {
            throw std::logic_error("overlapping nghttp3 header callbacks");
        }
        stream->decoding_section_ = kind;
        if (stream->message_.read_aborted()) {
            return;
        }
        if (kind == http_field_section::trailer) {
            stream->section_.emplace<trailer_section>(inline_trailers_);
        } else {
            auto& decoder = stream->section_.emplace<head_section>(inline_header_).get();
            if (role_ == http_connection_role::server) {
                decoder.emplace<detail::binary_request_head_decoder>(static_cast<http_stream_id>(stream_id), http_protocol_version::http3, static_cast<bool>(stream->early_data_));
            } else {
                decoder.emplace<detail::binary_response_head_decoder>(http_protocol_version::http3, stream->message_.request_method());
            }
        }
        ++active_header_blocks_;
    });
}

int http3_connection::impl::begin_headers_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept {
    return static_cast<impl*>(user_data)->begin_section(stream_id, static_cast<stream_state*>(stream_user_data), http_field_section::header);
}

int http3_connection::impl::begin_trailers_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept {
    return static_cast<impl*>(user_data)->begin_section(stream_id, static_cast<stream_state*>(stream_user_data), http_field_section::trailer);
}

int http3_connection::impl::recv_header_callback(nghttp3_conn*, std::int64_t stream_id, std::int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream == nullptr || (!stream->message_.read_aborted() && !stream->decoding_section_)) {
            throw std::logic_error("nghttp3 header callback without section");
        }
        if (stream->message_.read_aborted()) {
            return;
        }
        const auto name_view = rcbuf_view(name);
        const auto value_view = rcbuf_view(value);
        auto* trailers = std::get_if<trailer_section>(&stream->section_);
        const bool valid = trailers != nullptr
            ? trailers->get().accept_header(self.role_, name_view, value_view)
            : detail::accept_binary_header(std::get<head_section>(stream->section_).get(), self.role_, name_view, value_view, self.local_settings_.request_target_policy_);
        if (!valid) {
            self.reject_received_message(*stream);
        }
    });
}

int http3_connection::impl::end_headers_callback(nghttp3_conn*, std::int64_t stream_id, int fin, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    const int status = callback_guard(self, [&] {
        auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream == nullptr || (!stream->message_.read_aborted() && !stream->decoding_section_)) {
            throw std::logic_error("nghttp3 ended unknown field section");
        }
        const auto raw = self.raw_header_inspector_.take_section(stream_id);
        if (raw.rejected_) {
            self.reject_received_message(*stream);
        }
        const auto section = std::exchange(stream->decoding_section_, std::nullopt);
        if (stream->message_.read_aborted()) {
            return;
        }
        --self.active_header_blocks_;
        if (section == http_field_section::trailer) {
            if (!stream->message_.receive_trailers()) {
                self.reject_received_message(*stream);
                return;
            }
            std::get<trailer_section>(stream->section_).get().budget_ = raw.trailer_budget_;
            ++self.received_stream_progress_;
            return;
        }
        auto& decoder = std::get<head_section>(stream->section_).get();
        if (auto* request = std::get_if<detail::binary_request_head_decoder>(&decoder)) {
            if ((raw.connect_length_ && !request->has_content_length() && !request->accept_header("content-length", rcbuf_view(raw.connect_length_.get()), self.local_settings_.request_target_policy_)) ||
                !stream->message_.receive_request_head(*request, {.stream_ended_ = fin != 0, .enable_connect_protocol_ = self.enable_connect_protocol_})) {
                self.reject_received_message(*stream);
                return;
            }
            if (stream_id == NGHTTP3_SHUTDOWN_NOTICE_STREAM_ID) {
                // A PRIORITY_UPDATE or partial HEADERS can create the native
                // stream before GOAWAY, bypassing nghttp3's new-stream check.
                if (self.drain_.local_draining() || self.drain_.final_goaway_submitted()) {
                    self.reject_received_message(*stream, http3_error_code::request_rejected, fin != 0);
                    return;
                }
                self.request_ids_exhausted_ = true;
            }
            self.events_.push(http3_event(std::move(*request).take_event()));
        } else {
            const auto result = self.events_.receive_response_head(static_cast<http_stream_id>(stream_id), stream->message_, std::get<detail::binary_response_head_decoder>(decoder), fin != 0, self.progress_, raw.final_response_has_length_);
            if (result == detail::binary_response_result::invalid_message) {
                self.reject_received_message(*stream);
                return;
            }
            if (result == detail::binary_response_result::invalid_datagram) {
                self.reject_received_message(*stream, http3_error_code::datagram_error, fin != 0);
                return;
            }
            if (result == detail::binary_response_result::cancel_request) {
                ++self.received_stream_progress_;
                self.reject_received_message(*stream, http3_error_code::request_cancelled, fin != 0);
                return;
            }
            if (result == detail::binary_response_result::submit_empty_fin && !stream->write_aborted()) {
                // Rejection leaves no application writer to wake a stalled reader.
                const int resumed = self.resume_body_stream(*stream);
                self.throw_if_no_memory(resumed);
                if (resumed != 0) {
                    throw std::logic_error("failed to finish rejected HTTP/3 CONNECT");
                }
            }
        }
        ++self.received_stream_progress_;
        stream->section_.emplace<std::monostate>();
    });
    return self.connection_error_ ? NGHTTP3_ERR_CALLBACK_FAILURE : status;
}

int http3_connection::impl::stop_sending_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    if (self.suppress_transport_callbacks_) {
        return 0;
    }
    return callback_guard(self, [&] {
        // Beyond GOAWAY nghttp3 rejects before begin_headers. Keep the local
        // decision so a peer echo cannot become a new abort at retirement.
        const bool rejected = error == NGHTTP3_H3_REQUEST_REJECTED;
        auto* stream = rejected ? &self.ensure_stream(stream_id) : self.find_stream(stream_id);
        if (stream != nullptr) {
            if (stream->message_.read_aborted()) {
                return;
            }
            if (rejected) {
                stream->disposition_ = stream_disposition::rejected_request;
            }
            self.mark_stream_read_aborted(*stream);
            stream->note_abort(http_stream_close_source::local);
        } else if ((stream_id & 2) == 0) {
            self.raw_header_inspector_.abort_stream_read(stream_id);
        }
        self.progress_.mark_stream(static_cast<http_stream_id>(stream_id));
        // nghttp3 discards requests beyond GOAWAY without decoding them.
        // Abandoning the read still requires QPACK cancellation (RFC 9204 §2.2.2.2).
        if ((stream_id & 3) == 0 && self.local_settings_.qpack_max_dtable_capacity_ != 0) {
            self.deferred_shutdowns_.push_back({stream_id, {.read_ = true}});
        }
        if (!self.received_fin(stream_id, stream)) {
            self.publish_action(stream_id, http3_transport_action::stop_sending, static_cast<http3_error_code>(error), http3_transport_action_origin::local);
        }
    });
}

int http3_connection::impl::reset_stream_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    if (self.suppress_transport_callbacks_) {
        return 0;
    }
    return callback_guard(self, [&] {
        if (auto* stream = self.find_stream(stream_id); stream != nullptr) {
            if (stream->write_aborted()) {
                return;
            }
            self.abort_stream(*stream, {.write_ = true});
            stream->note_abort(http_stream_close_source::local);
        }
        self.progress_.mark_stream(static_cast<http_stream_id>(stream_id));
        self.publish_action(stream_id, http3_transport_action::reset_stream, static_cast<http3_error_code>(error), http3_transport_action_origin::local);
    });
}

int http3_connection::impl::end_stream_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream == nullptr || stream->message_.read_aborted()) {
            return;
        }
        auto* section = std::get_if<trailer_section>(&stream->section_);
        if (!self.events_.finish_read(static_cast<http_stream_id>(stream_id), stream->message_, section ? &section->get() : nullptr)) {
            self.reject_received_message(*stream);
            return;
        }
        self.refund_if_complete(*stream);
        ++self.received_stream_progress_;
        if (section != nullptr) {
            stream->section_.emplace<std::monostate>();
        }
    });
}

void http3_connection::impl::report_goaway_unprocessed(std::int64_t goaway_id) {
    detail::http_header_descriptor_storage<stream_state*, 64> candidates;
    std::size_t signals = 0;
    streams_.for_each([&](stream_state& stream) {
        // A response abandoned by the owner or rejected by either decoder
        // must not be reclassified as retryable (RFC 9114 §§4.1.1–2, 5.2).
        if ((stream.id_ & 3) == 0 && stream.id_ >= goaway_id && stream.can_report_unprocessed()) {
            candidates.append(&stream);
            // One unprocessed event, plus a cancellation for each open half.
            signals += 1U + static_cast<std::size_t>(stream.read_open_on_transport()) + static_cast<std::size_t>(stream.write_open_on_transport());
        }
    });
    events_.reserve_signals(signals);
    auto ordered = candidates.mutable_view();
    std::ranges::sort(ordered, {}, &stream_state::id_);
    // Reporting queues events without erasing any stream.
    for (auto* stream : ordered) {
        report_unprocessed(*stream);
    }
}

int http3_connection::impl::shutdown_callback(nghttp3_conn*, std::int64_t id, void* user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    const bool client = self.role_ == http_connection_role::client;
    // RFC 9114 §§4.1.1, 5.2: don't accept an inclusive rejection cutoff
    // that excludes a request already answered, even provisionally.
    if (client && id <= self.highest_response_id_) {
        (void)self.fail(http3_error_code::id_error);
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    return callback_guard(self, [&] {
        const auto cutoff = static_cast<http_stream_id>(id);
        const bool notice = cutoff == (client ? NGHTTP3_SHUTDOWN_NOTICE_STREAM_ID : NGHTTP3_SHUTDOWN_NOTICE_PUSH_ID);
        self.drain_.mark_peer_draining();
        self.progress_.mark_wake_all();
        self.events_.push(http3_goaway_event(notice ? std::nullopt : std::optional<http_stream_id>(cutoff)));
        // A server's notice is still an inclusive cutoff at the last request ID.
        if (client && (!notice || self.streams_.contains(id))) {
            self.report_goaway_unprocessed(id);
        }
    });
}

int http3_connection::impl::stream_close_callback(nghttp3_conn*, std::uint32_t flags, std::int64_t stream_id, std::uint64_t receive_error, std::uint64_t send_error, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    const auto* stream = stream_user_data != nullptr ? static_cast<const stream_state*>(stream_user_data) : self.find_stream(stream_id);
    const bool has_rx = (flags & NGHTTP3_STREAM_CLOSE_FLAG_RX_APP_ERROR_CODE_SET) != 0;
    const bool has_tx = (flags & NGHTTP3_STREAM_CLOSE_FLAG_TX_APP_ERROR_CODE_SET) != 0;
    const auto rx = static_cast<http3_error_code>(receive_error);
    const auto rejection = stream ? stream->rejection_error() : std::nullopt;
    // An ignored unidirectional stream already ended at FIN or RESET_STREAM.
    const bool ended_uni = (stream_id & 2) != 0 && self.raw_header_inspector_.unidirectional_finished(stream_id);
    const bool notify = !ended_uni && !(stream && stream->unprocessed()) && (has_rx || has_tx || rejection);
    const bool rejected = has_rx && self.peer_rejected_request(stream, rx);
    const auto source = stream && stream->abort_source_ ? *stream->abort_source_ : (has_rx ? http_stream_close_source::peer : http_stream_close_source::local);
    self.retire_stream(stream_id);
    if (!notify) {
        return 0;
    }
    const auto tx = static_cast<http3_error_code>(send_error);
    // Prefer a known failure (RX before TX). An unknown value has no error
    // semantics but carries more diagnostic information than H3_NO_ERROR.
    auto error = has_rx ? rx : http3_error_code::no_error;
    if (has_tx && (error == http3_error_code::no_error || (effective_http_error(error) == http3_error_code::no_error && effective_http_error(tx) != http3_error_code::no_error))) {
        error = tx;
    }
    // A transport close without an effective error does not undo a local
    // HTTP rejection, even when QUIC reports an explicit H3_NO_ERROR.
    if (rejection && effective_http_error(error) == http3_error_code::no_error) {
        error = *rejection;
    }
    return callback_guard(self, [&] {
        if (rejected) {
            // The reset was first reported at retirement; no open half remains.
            self.events_.push(detail::http_stream_event_access::make<http_stream_request_unprocessed_event>(static_cast<http_stream_id>(stream_id)));
        } else {
            self.events_.push(detail::http_stream_event_access::make<http3_event::stream_closed_type>(static_cast<http_stream_id>(stream_id), error, source));
        }
    });
}

http3_transport_status http3_connection::impl::shutdown_stream(std::int64_t stream_id, std::optional<http3_error_code> peer_error, http3_transport_action action) {
    if (peer_error && !accept_peer_stream(stream_id)) {
        return http3_transport_status::protocol_error;
    }
    const stream_halves halves{.read_ = action == http3_transport_action::reset_stream, .write_ = action == http3_transport_action::stop_sending};
    auto* stream = stream_for_shutdown(stream_id);
    if (!stream && (stream_id & 3) == 0) {
        return http3_transport_status::accepted;
    }
    // Evaluate before RESET_STREAM aborts the read half. A later STOP_SENDING
    // cannot turn an already cancelled response into a rejected request.
    const bool rejected = peer_error && peer_rejected_request(stream, *peer_error);
    if (stream) {
        // RESET_STREAM and STOP_SENDING terminate independent halves. A
        // duplicate must not cancel QPACK again or reclassify a cancellation
        // as a retryable rejection (RFC 9000 §§3.2–3.5, RFC 9114 §4.1.1).
        // Data Read is terminal (RFC 9000 §3.2). A transport FIN alone
        // is not enough: blocked QPACK sections can still need cancellation
        // (RFC 9204 §2.2.2.2).
        if (halves.read_ ? !stream->message_.read_open() : stream->write_aborted()) {
            return http3_transport_status::accepted;
        }
        progress_.mark_stream(static_cast<http_stream_id>(stream_id));
        if (peer_error) {
            if (!accept_peer_abort(stream_id, stream)) {
                return fail(http3_error_code::excessive_load).status_;
            }
        } else {
            stream->note_abort(http_stream_close_source::local);
        }
        abort_stream(*stream, halves);
    }
    if (connection_error_) {
        return http3_transport_status::protocol_error;
    }
    if (!peer_error || (stream && stream->unprocessed())) {
        return http3_transport_status::accepted;
    }
    try {
        if (rejected) {
            report_unprocessed(*stream);
            return connection_error_ ? http3_transport_status::protocol_error : http3_transport_status::accepted;
        }
        if (halves.read_ && (stream_id & 2) != 0) {
            // RESET_STREAM fixes the final size just like FIN. Keep that
            // fact until close_stream(), even if the type never arrived.
            (void)raw_header_inspector_.finish_before_stream_type(stream_id);
        }
        publish_action(stream_id, action, *peer_error, http3_transport_action_origin::peer);
    } catch (...) {
        (void)fail(http3_error_code::internal_error);
        throw;
    }
    return http3_transport_status::accepted;
}

}  // namespace ruvia
