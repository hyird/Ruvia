#include "ruvia/http3_connection.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <vector>

#include <nghttp3/nghttp3.h>

#include "fields/http_advertisement_payload.h"
#include "fields/http_field_validation.h"
#include "http3/http3_connection_impl.h"
#include "message/http_stream_end.h"
#include "multiplexed/http_c_library_memory.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_observation.h"
#include "ruvia/quic_varint.h"
#include "uri/http_uri_syntax.h"

namespace ruvia {
namespace {

// RFC 9000 §§16, 19.4–5: unknown application errors are valid, but
// transport feedback must still describe a representable QUIC varint.
[[nodiscard]] bool valid_stream_error(std::optional<http3_error_code> error) noexcept {
    return !error || static_cast<std::uint64_t>(*error) <= quic_varint_max;
}

}  // namespace

std::size_t http3_stream_output::byte_size() const noexcept {
    std::size_t total = 0;
    for (std::size_t index = 0; index < buffer_count_; ++index) {
        total += buffers_[index].size();
    }
    return total;
}

http3_wire_settings http3_connection::impl::wire_settings() const noexcept {
    return {
        .enable_connect_protocol_ = enable_connect_protocol_,
        .h3_datagram_ = local_settings_.enable_h3_datagram_,
        .max_field_section_size_ = local_settings_.max_field_section_size_,
        .qpack_max_dtable_capacity_ = local_settings_.qpack_max_dtable_capacity_,
        .qpack_blocked_streams_ = local_settings_.qpack_blocked_streams_,
    };
}

http3_connection::impl::impl(const detail::http3_engine_options& options, const http3_codec_options& codec, std::size_t origin_bytes) :
    role_(options.role_),
    credit_ledger_(detail::http_received_data_target::create(codec.received_data_credit_sink_, codec.received_data_credit_context_)),
    memory_(codec.memory_),
    memory_table_(detail::make_c_library_mem_table<nghttp3_mem>(memory_)),
    local_settings_(options.settings_),
    observers_(options.observers_),
    enable_connect_protocol_(options.enable_connect_protocol_),
    own_data_events_(codec.own_data_events_),
    raw_header_inspector_(role_, local_settings_, observers_, options.receive_origin_advertisements_, memory_, memory_table_) {
    static const nghttp3_callbacks callbacks = [] {
        nghttp3_callbacks value{};
        value.acked_stream_data = acked_stream_data_callback;
        value.recv_data = recv_data_callback;
        value.deferred_consume = deferred_consume_callback;
        value.begin_headers = begin_headers_callback;
        value.recv_header = recv_header_callback;
        value.end_headers = end_headers_callback;
        value.begin_trailers = begin_trailers_callback;
        value.recv_trailer = recv_header_callback;
        value.end_trailers = end_headers_callback;
        value.stop_sending = stop_sending_callback;
        value.end_stream = end_stream_callback;
        value.reset_stream = reset_stream_callback;
        value.shutdown = shutdown_callback;
        value.stream_close2 = stream_close_callback;
        value.recv_settings2 = recv_settings_callback;
        return value;
    }();

    const auto wire = wire_settings();
    nghttp3_settings settings;
    nghttp3_settings_default(&settings);
    settings.max_field_section_size = wire.max_field_section_size_;
    settings.qpack_max_dtable_capacity = static_cast<std::size_t>(wire.qpack_max_dtable_capacity_);
    settings.qpack_encoder_max_dtable_capacity = settings.qpack_max_dtable_capacity;
    settings.qpack_blocked_streams = static_cast<std::size_t>(wire.qpack_blocked_streams_);
    settings.enable_connect_protocol = wire.enable_connect_protocol_ ? 1 : 0;
    settings.h3_datagram = wire.h3_datagram_ ? 1 : 0;
    nghttp3_vec origin_list{};
    if (origin_bytes != 0) {
        initial_origin_payload_ = std::make_unique_for_overwrite<std::uint8_t[]>(origin_bytes);
        detail::write_http_origin_payload(as_mutable_bytes(std::span(initial_origin_payload_.get(), origin_bytes)), options.origins_);
        origin_list = {.base = initial_origin_payload_.get(), .len = origin_bytes};
        settings.origin_list = &origin_list;
    }

    nghttp3_conn* raw_connection = nullptr;
    const int result = role_ == http_connection_role::client ? nghttp3_conn_client_new(&raw_connection, &callbacks, &settings, &memory_table_, this) : nghttp3_conn_server_new(&raw_connection, &callbacks, &settings, &memory_table_, this);
    if (result != 0) {
        memory_.throw_if_nomem(result, NGHTTP3_ERR_NOMEM);
        memory_.rethrow_if_failed();
        throw std::runtime_error("failed to create nghttp3 connection");
    }
    connection_.reset(raw_connection);
    nghttp3_conn_set_max_concurrent_streams(connection_.get(), local_settings_.max_concurrent_streams_);
    if (role_ == http_connection_role::server) {
        extend_client_stream_limit(options.initial_client_stream_limit_);
    }
}

http3_connection::impl::~impl() {
    // Queued events still own credits; they are destroyed after the sink
    // is detached, like every credit that outlives the codec.
    credit_ledger_.reset();
    connection_.reset();
}

http3_transport_result http3_connection::impl::fail(http3_error_code error) noexcept {
    progress_.mark_wake_all();
    if (!connection_error_) {
        connection_error_ = error;
    }
    return {.status_ = http3_transport_status::protocol_error, .error_code_ = connection_error_};
}

http3_transport_result http3_connection::impl::fail(int library_error) noexcept {
    return fail(static_cast<http3_error_code>(nghttp3_err_infer_quic_app_error_code(library_error)));
}

http3_transport_status http3_connection::impl::transport_status_from(int result) noexcept {
    if (result == 0) {
        return http3_transport_status::accepted;
    }
    if (result == NGHTTP3_ERR_WOULDBLOCK) {
        return http3_transport_status::would_block;
    }
    if (result == NGHTTP3_ERR_CONN_CLOSING) {
        return http3_transport_status::closed;
    }
    if (result == NGHTTP3_ERR_STREAM_NOT_FOUND || result == NGHTTP3_ERR_STREAM_IN_USE || result == NGHTTP3_ERR_INVALID_ARGUMENT || result == NGHTTP3_ERR_INVALID_STATE) {
        return http3_transport_status::invalid_state;
    }
    return fail(result).status_;
}

http_submit_status http3_connection::impl::submit_status_from(int result) noexcept {
    switch (transport_status_from(result)) {
        case http3_transport_status::accepted:
            return http_submit_status::accepted;
        case http3_transport_status::invalid_state:
            return http_submit_status::invalid_state;
        default:
            return http_submit_status::closed;
    }
}

void http3_connection::impl::throw_if_no_memory(int result) {
    if (result == NGHTTP3_ERR_NOMEM || memory_.failed()) {
        (void)fail(http3_error_code::internal_error);
        memory_.throw_if_nomem(result, NGHTTP3_ERR_NOMEM);
        memory_.rethrow_if_failed();
    }
}

void http3_connection::impl::rethrow_callback_error() {
    if (callback_error_.has_failure()) {
        (void)fail(http3_error_code::internal_error);
        callback_error_.rethrow_if_failed();
    }
    if (memory_.failed()) {
        (void)fail(http3_error_code::internal_error);
        memory_.rethrow_if_failed();
    }
}

void http3_connection::impl::abandon_header_block(stream_state& stream) noexcept {
    // After an abort QPACK may still finish the observed section, but the
    // decoder and any trailers waiting for FIN are no longer needed.
    if (stream.decoding_section_ && !std::holds_alternative<std::monostate>(stream.section_)) {
        --active_header_blocks_;
    }
    stream.section_.emplace<std::monostate>();
}

void http3_connection::impl::fin_ready_list::push_back(stream_state& stream) noexcept {
    auto& node = stream.fin_link_;
    if (node.linked_) {
        return;
    }
    node.previous_ = last_;
    node.next_ = nullptr;
    if (last_ != nullptr) {
        last_->fin_link_.next_ = &stream;
    } else {
        first_ = &stream;
    }
    last_ = &stream;
    node.linked_ = true;
}

void http3_connection::impl::fin_ready_list::erase(stream_state& stream) noexcept {
    auto& node = stream.fin_link_;
    if (!node.linked_) {
        return;
    }
    if (node.previous_ != nullptr) {
        node.previous_->fin_link_.next_ = node.next_;
    } else {
        first_ = node.next_;
    }
    if (node.next_ != nullptr) {
        node.next_->fin_link_.previous_ = node.previous_;
    } else {
        last_ = node.previous_;
    }
    node.previous_ = nullptr;
    node.next_ = nullptr;
    node.linked_ = false;
}

void http3_connection::impl::set_write_phase(stream_state& stream, write_phase phase) noexcept {
    // nghttp3 unschedules a zero-byte FIN on first offer. Keep only sendable
    // retries here; neither exposing a FIN nor returning credit may allocate.
    if (phase == write_phase::fin_ready) {
        fin_ready_.push_back(stream);
    } else {
        fin_ready_.erase(stream);
    }
    stream.write_phase_ = phase;
}

http3_transport_result http3_connection::impl::apply_shutdown(std::int64_t id, stream_halves halves) {
    const detail::scoped_value_guard suppress(suppress_transport_callbacks_, true);
    if (halves.write_) {
        nghttp3_conn_shutdown_stream_write(connection_.get(), id);
    }
    const int result = halves.read_ ? nghttp3_conn_shutdown_stream_read(connection_.get(), id) : 0;
    rethrow_callback_error();
    throw_if_no_memory(result);
    return result == 0 ? http3_transport_result{} : fail(result);
}

void http3_connection::impl::abort_stream(stream_state& stream, stream_halves halves) {
    if (halves.read_) {
        mark_stream_read_aborted(stream);
    }
    if (halves.write_) {
        mark_stream_write_aborted(stream);
    }
    if (role_ == http_connection_role::client && !stream.message_.head_submitted()) {
        // No native stream or QPACK references exist before submission.
        return;
    }
    // Neither native shutdown operation may re-enter nghttp3 from a callback.
    if (input_.id_ >= 0) {
        deferred_shutdowns_.push_back({stream.id_, halves});
    } else {
        (void)apply_shutdown(stream.id_, halves);
    }
}

void http3_connection::impl::refund_if_complete(const stream_state& stream) noexcept {
    // Called when either FIN becomes final. Only the second transition can
    // repay a reset; neither handler completion nor QUIC ACKs are a FIN.
    if (role_ == http_connection_role::server && stream.message_.read_ended() && stream.write_phase_ == write_phase::fin_committed) {
        reset_budget_.refund_completed_stream();
    }
}

bool http3_connection::impl::accept_peer_abort(std::int64_t id, stream_state* stream) noexcept {
    if (stream && !stream->note_abort(http_stream_close_source::peer)) {
        return true;
    }
    return role_ != http_connection_role::server || (id & 3) != 0 || reset_budget_.charge_peer_reset();
}

std::unique_ptr<http3_connection::impl> http3_connection::impl::create(const detail::http3_engine_options& options, const http3_codec_options& codec) {
    constexpr auto max_qpack_setting = (std::min)(quic_varint_max, static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()));
    const auto& s = options.settings_;
    if (s.max_field_section_size_ == 0 || s.max_concurrent_streams_ == 0 || s.max_stream_output_bytes_ == 0 || s.max_field_section_size_ > quic_varint_max || s.qpack_max_dtable_capacity_ > max_qpack_setting || s.qpack_blocked_streams_ > max_qpack_setting || !detail::is_valid_http_request_target_policy(s.request_target_policy_)) {
        throw std::invalid_argument("invalid HTTP/3 connection options");
    }
    std::size_t origin_bytes = 0;
    if (!options.origins_.empty()) {
        const auto size = http_origin_payload_size(options.origins_);
        if (!size) {
            throw std::invalid_argument("invalid HTTP/3 initial ORIGIN advertisement");
        }
        origin_bytes = *size;
    }
    return std::make_unique<impl>(options, codec, origin_bytes);
}

http3_connection::http3_connection(std::unique_ptr<impl> connection) noexcept :
    impl_(std::move(connection)) {}

http3_connection http3_connection::client(const http3_client_options& options, const http3_codec_options& codec) {
    return http3_connection(impl::create(detail::http3_engine_options(options), codec));
}

http3_connection http3_connection::server(const http3_server_options& options, const http3_codec_options& codec) {
    return http3_connection(impl::create(detail::http3_engine_options(options, options.settings_.max_concurrent_streams_), codec));
}

http3_connection::~http3_connection() = default;
http3_connection::http3_connection(http3_connection&&) noexcept = default;
http3_connection& http3_connection::operator=(http3_connection&&) noexcept = default;

http_connection_role http3_connection::role() const noexcept {
    return impl_->role_;
}

http3_transport_status http3_connection::bind_control_streams(http_stream_id control_stream_id, http_stream_id qpack_encoder_stream_id, http_stream_id qpack_decoder_stream_id) {
    if (impl_->connection_error_) {
        return http3_transport_status::closed;
    }
    const auto native_control = detail::try_http3_stream_id(control_stream_id);
    const auto native_encoder = detail::try_http3_stream_id(qpack_encoder_stream_id);
    const auto native_decoder = detail::try_http3_stream_id(qpack_decoder_stream_id);
    if (impl_->control_streams_bound() || !native_control || !native_encoder || !native_decoder || *native_control == *native_encoder || *native_control == *native_decoder || *native_encoder == *native_decoder) {
        return http3_transport_status::invalid_state;
    }
    // RFC 9000 §2.1: all three are locally initiated unidirectional streams.
    const auto local_uni = impl_->role_ == http_connection_role::client ? 2U : 3U;
    if ((control_stream_id & 3U) != local_uni || (qpack_encoder_stream_id & 3U) != local_uni || (qpack_decoder_stream_id & 3U) != local_uni) {
        return http3_transport_status::invalid_state;
    }
    int result = nghttp3_conn_bind_control_stream(impl_->connection_.get(), *native_control);
    if (result == 0) {
        result = nghttp3_conn_bind_qpack_streams(impl_->connection_.get(), *native_encoder, *native_decoder);
    }
    impl_->throw_if_no_memory(result);
    if (result != 0) {
        return impl_->transport_status_from(result);
    }
    impl_->control_stream_id_ = *native_control;
    impl_->local_unidirectional_output_[0].id_ = *native_control;
    impl_->local_unidirectional_output_[1].id_ = *native_encoder;
    impl_->local_unidirectional_output_[2].id_ = *native_decoder;
    return impl_->reply_to_goaway().status_;
}

http3_transport_result http3_connection::read_stream(http_stream_id stream_id, std::span<const std::byte> bytes, http_stream_end end_stream, std::uint64_t ts_nanoseconds) & {
    const bool fin = detail::checked_stream_ends(end_stream);
    if (events_pending() && !impl_->packet_input_) {
        return {.status_ = http3_transport_status::events_pending};
    }
    const auto native_id = impl_->transport_stream_id(stream_id, {.read_ = true});
    if (!native_id) {
        return {.status_ = native_id.error(), .error_code_ = impl_->connection_error_};
    }
    // A FIN fixes the final size, even with an incomplete stream type
    // or while QPACK still owes us the head (RFC 9000 §4.5).
    if ((*native_id & 2) != 0 && impl_->raw_header_inspector_.unidirectional_finished(*native_id)) {
        return {.status_ = bytes.empty() ? http3_transport_status::accepted : http3_transport_status::invalid_state};
    }
    int inspector_error = 0;
    nghttp3_ssize result = 0;
    std::size_t credit = 0;
    try {
        do {
            detail::http3_raw_header_inspector::stream_input input;
            auto* existing = (*native_id & 3) == 0 ? impl_->find_stream(*native_id) : nullptr;
            if (existing ? existing->received_fin_ || existing->transport_retired_ : (*native_id & 3) == 0 && !impl_->request_ids_.available_slot(*native_id)) {
                return {.status_ = bytes.empty() ? http3_transport_status::accepted : http3_transport_status::invalid_state};
            }
            const bool track_bidi = impl_->role_ == http_connection_role::server || existing != nullptr;
            const bool read_aborted = existing != nullptr && existing->message_.read_aborted();
            const bool awaiting_response = existing && impl_->role_ == http_connection_role::client && existing->message_.head_submitted() && !existing->response_started_;
            inspector_error = impl_->raw_header_inspector_.inspect_stream(*native_id, bytes, existing ? &existing->message_ : nullptr, awaiting_response, input);
            // A complete HEADERS type identifies a response even if its length
            // is split across reads, before nghttp3 can begin the section.
            // Keep that evidence across reset and retirement (RFC 9114 §§4.1.1, 5.2).
            if (awaiting_response && input.saw_headers_) {
                impl_->note_response(*existing);
            }
            if (read_aborted) {
                // STOP_SENDING can precede the first request byte. In that
                // case nghttp3 had no stream to mark shut down. Return credit
                // without reopening QPACK after Stream Cancellation (RFC 9000
                // §3.5, RFC 9204 §2.2.2.2). Still record FIN below.
                credit += bytes.size();
                break;
            }
            // RFC 9114 §6.2 permits FIN before a complete stream type.
            if (fin && (*native_id & 2) != 0 && inspector_error == 0 && impl_->raw_header_inspector_.finish_before_stream_type(*native_id)) {
                return {.credit_bytes_ = bytes.size()};
            }
            // Do not let nghttp3 downgrade a field budget violation to a stream reset.
            if (inspector_error == NGHTTP3_ERR_H3_EXCESSIVE_LOAD) {
                return impl_->fail(inspector_error);
            }
            // FIN can precede decoding of the last 1xx. Cancel the incomplete
            // response before nghttp3 resumes it on the encoder stream and
            // turns the missing final head into a connection error (§4.1.2).
            for (const auto id : input.resumed_interims_) {
                if (auto* stream = impl_->find_stream(id); stream && stream->received_fin_) {
                    impl_->reject_received_message(*stream);
                }
            }
            auto chunk = bytes.first(bytes.size() - input.trailing_bytes_);
            bytes = bytes.last(input.trailing_bytes_);
            // Defer the last length byte and partial push ID until the ID arrives.
            // Resuming always fails; replay it for native frame-order checks.
            if (input.resume_) {
                chunk = {&*input.resume_, 1};
            } else if (input.deferred_bytes_ != 0) {
                chunk = chunk.first(chunk.size() - input.deferred_bytes_);
                credit += input.deferred_bytes_;
            }
            // RFC 9114 §§4.1, 4.1.2: FIN is not an unexpected frame.
            // Let nghttp3 check the frames, but keep a missing request or
            // final response (even after 1xx) local to the request stream.
            // nghttp3 skips zero-length trailers. Never let it publish a
            // successful end for a field section the inspector failed to decode.
            const bool at_fin = fin && bytes.empty() && inspector_error == 0;
            const bool missing_head = at_fin && track_bidi && impl_->raw_header_inspector_.fin_before_final_headers(*native_id);
            auto* incomplete = missing_head ? (existing ? existing : &impl_->ensure_stream(*native_id)) : nullptr;
            // nghttp3 checks critical-stream FIN before parsing the payload.
            // Process those bytes first, then report closure via inspect_fin
            // below, just as if QUIC had delivered FIN separately (§6.2.1).
            const bool defer_fin = at_fin && !chunk.empty() && (*native_id & 2) != 0 && impl_->raw_header_inspector_.inspect_fin(*native_id) < 0;
            const detail::scoped_value_guard input_scope(impl_->input_, impl::stream_input{*native_id, fin});
            result = nghttp3_conn_read_stream2(impl_->connection_.get(), *native_id, reinterpret_cast<const std::uint8_t*>(chunk.data()), chunk.size(), at_fin && !incomplete && !defer_fin ? 1 : 0, ts_nanoseconds);
            impl_->rethrow_callback_error();
            if (result < 0 || inspector_error < 0) {
                break;
            }
            credit += static_cast<std::size_t>(result);
            if (incomplete) {
                const auto error = impl_->role_ == http_connection_role::server ? http3_error_code::request_incomplete : http3_error_code::message_error;
                impl_->reject_received_message(*incomplete, error, true);
            }
            if (input.origin_) {
                impl_->events_.push(http3_event(std::move(*input.origin_)));
            }
        } while (!bytes.empty());
    } catch (...) {
        (void)impl_->fail(http3_error_code::internal_error);
        throw;
    }
    // A FIN can coincide with the last byte of a critical stream type or
    // cut short a frame type. nghttp3 misses the former and generalizes the latter.
    // A wire error already detected before FIN must not be replaced by
    // truncation or critical-stream closure just because FIN shared the read.
    if (fin && inspector_error == 0 && (result >= 0 || result == NGHTTP3_ERR_H3_GENERAL_PROTOCOL_ERROR)) {
        if (const auto error = impl_->raw_header_inspector_.inspect_fin(*native_id); error < 0) {
            return impl_->fail(error);
        }
        if ((*native_id & 3) == 0) {
            if (auto* stream = impl_->find_stream(*native_id)) {
                stream->received_fin_ = true;
            }
        }
    }
    if (result < 0) {
        impl_->throw_if_no_memory(static_cast<int>(result));
        // nghttp3 maps oversized literals to H3_INTERNAL_ERROR without
        // distinguishing encoder instructions from (possibly blocked) fields.
        // A missing QPACK prefix is not a decoded head missing pseudo-fields.
        if ((result == NGHTTP3_ERR_QPACK_HEADER_TOO_LARGE && inspector_error < 0) ||
            (result == NGHTTP3_ERR_MALFORMED_HTTP_MESSAGING && inspector_error == NGHTTP3_ERR_QPACK_DECOMPRESSION_FAILED)) {
            return impl_->fail(inspector_error);
        }
        // nghttp3 treats every push priority update as an unknown push ID,
        // even with a forbidden sender or missing ID (RFC 9218 §7.2).
        if (result == NGHTTP3_ERR_H3_ID_ERROR && (inspector_error == NGHTTP3_ERR_H3_FRAME_UNEXPECTED || inspector_error == NGHTTP3_ERR_H3_FRAME_ERROR)) {
            return impl_->fail(inspector_error);
        }
        // nghttp3 rejects all push. Preserve the more specific wire cause
        // except on a connected stream, where the frame itself is forbidden.
        if ((result == NGHTTP3_ERR_H3_FRAME_UNEXPECTED || result == NGHTTP3_ERR_H3_STREAM_CREATION_ERROR) &&
            (inspector_error == NGHTTP3_ERR_H3_ID_ERROR || inspector_error == NGHTTP3_ERR_H3_FRAME_ERROR)) {
            const auto* stream = impl_->find_stream(*native_id);
            if (!stream || !stream->message_.tunnel_established()) {
                return impl_->fail(inspector_error);
            }
        }
        return impl_->fail(static_cast<int>(result));
    }
    if (inspector_error < 0) {
        return impl_->fail(inspector_error);
    }
    for (const auto& shutdown : impl_->deferred_shutdowns_) {
        const auto applied = impl_->apply_shutdown(shutdown.id_, shutdown.halves_);
        if (applied.status_ != http3_transport_status::accepted) {
            return applied;
        }
    }
    impl_->deferred_shutdowns_.clear();
    if (const auto reply = impl_->reply_to_goaway(); reply.status_ != http3_transport_status::accepted) {
        return reply;
    }
    return {.credit_bytes_ = credit};
}

std::optional<http3_event> http3_connection::next_event() & {
    const auto lookup = [this](http_stream_id id) {
        return impl_->find_stream(static_cast<std::int64_t>(id));
    };
    return impl_->events_.next(lookup, [](auto&& event) noexcept {
        return http3_event(std::move(event));
    });
}

void http3_connection::impl::settings_output::offer(const http3_stream_output& output) noexcept {
    // A repeated or partially committed offer starts with bytes already scanned.
    auto skip = pending_;
    for (const auto buffer : std::span(output.buffers_).first(output.buffer_count_)) {
        if (skip >= buffer.size()) {
            skip -= buffer.size();
            continue;
        }
        auto bytes = buffer.subspan(skip);
        skip = 0;
        while (!bytes.empty()) {
            const auto before = bytes.size();
            const auto value = integer_.take(bytes);
            pending_ += before - bytes.size();
            if (value && --header_integers_ == 0) {
                pending_ += static_cast<std::size_t>(*value);
                return;
            }
        }
    }
}
http3_transport_result http3_connection::peek_output(std::size_t max_bytes, http3_stream_output& output) {
    impl_->output_offer_.reset();
    if (impl_->connection_error_) {
        return {.status_ = http3_transport_status::closed, .error_code_ = impl_->connection_error_};
    }
    output.stream_id_ = 0;
    output.buffer_count_ = 0;
    output.fin_ = false;
    if (const auto* stream = impl_->fin_ready_.front()) {
        impl_->output_offer_.emplace(stream->id_, 0, impl::output_kind::native_fin);
        output.stream_id_ = static_cast<http_stream_id>(stream->id_);
        output.fin_ = true;
        return {};
    }
    if (!impl_->control_output_.flushed()) {
        const auto control_id = *impl_->control_stream_id_;
        const auto bytes = impl_->control_output_.peek(impl_->connection_.get(), control_id);
        if (!bytes.empty()) {
            if (max_bytes == 0) {
                return {.status_ = http3_transport_status::would_block};
            }
            const auto offered = (std::min)(bytes.size(), max_bytes);
            output.stream_id_ = static_cast<http_stream_id>(control_id);
            output.buffers_[0] = bytes.first(offered);
            output.buffer_count_ = 1;
            impl_->output_offer_.emplace(control_id, offered, impl::output_kind::origin);
            return {};
        }
    }

    std::array<nghttp3_vec, 16> vectors;
    std::int64_t stream_id = -1;
    int fin = 0;
    nghttp3_ssize result;
    for (;;) {
        result = nghttp3_conn_writev_stream(impl_->connection_.get(), &stream_id, &fin, vectors.data(), vectors.size());
        impl_->rethrow_callback_error();
        if (result < 0) {
            impl_->throw_if_no_memory(static_cast<int>(result));
            return impl_->fail(static_cast<int>(result));
        }
        if (stream_id == -1) {
            return {.status_ = http3_transport_status::would_block};
        }
        if ((stream_id & 2) != 0) {
            break;
        }
        // Queuing HEADERS or changing priority can reschedule a blocked
        // request in nghttp3. Neither grants QUIC credit. Remove that stream
        // from the scheduler and let other streams make progress.
        auto& stream = *impl_->find_stream(stream_id);
        const bool blocked = stream.write_phase_ == impl::write_phase::blocked || stream.write_phase_ == impl::write_phase::fin_blocked;
        if (fin && result == 0) {
            impl_->set_write_phase(stream, blocked ? impl::write_phase::fin_blocked : impl::write_phase::fin_ready);
        }
        if (!blocked) {
            break;
        }
        nghttp3_conn_block_stream(impl_->connection_.get(), stream_id);
    }

    std::size_t offered = 0;
    for (nghttp3_ssize index = 0; index < result; ++index) {
        const auto& vector = vectors[static_cast<std::size_t>(index)];
        const auto count = (std::min)(vector.len, max_bytes - offered);
        if (count != 0) {
            output.buffers_[output.buffer_count_++] = {reinterpret_cast<const std::byte*>(vector.base), count};
            offered += count;
        }
        if (count < vector.len) {
            if (offered == 0) {
                return {.status_ = http3_transport_status::would_block};
            }
            fin = 0;
            break;
        }
    }
    output.stream_id_ = static_cast<http_stream_id>(stream_id);
    output.fin_ = fin != 0;
    if (impl_->local_settings_.enable_h3_datagram_ && impl_->settings_output_.header_integers_ != 0 && impl_->control_stream_id_ == stream_id) {
        impl_->settings_output_.offer(output);
    }
    impl_->output_offer_.emplace(stream_id, offered, output.fin_ ? impl::output_kind::native_fin : impl::output_kind::native);
    return {};
}

// Only the prefix newly accepted by QUIC advances this scanner. A packet can
// straddle frame boundaries or split even a frame header across datagrams.
std::size_t http3_connection::impl::count_accepted_data(const http3_stream_output& output, std::size_t bytes) noexcept {
    if (bytes == 0 || (output.stream_id_ & 2U) != 0) {
        return 0;
    }
    auto* stream = find_stream(static_cast<std::int64_t>(output.stream_id_));
    if (stream == nullptr) {
        return 0;
    }
    std::size_t data_bytes = 0;
    const auto count_payload = [&data_bytes](std::uint64_t type, std::span<const std::byte> payload, bool) noexcept {
        if (type == static_cast<std::uint64_t>(http3_frame_type::data)) {
            data_bytes += payload.size();
        }
        return true;
    };
    for (std::size_t i = 0; bytes != 0; ++i) {
        const auto buffer = output.buffers_[i];
        const auto take = (std::min)(bytes, buffer.size());
        stream->output_scanner_.scan(buffer.first(take), [](std::uint64_t, std::uint64_t) noexcept {}, count_payload);
        bytes -= take;
    }
    return data_bytes;
}

http3_transport_status http3_connection::commit_output(http_stream_id stream_id, std::size_t bytes) {
    const auto native_id = impl_->transport_stream_id(stream_id, {.write_ = true});
    if (!native_id) {
        return native_id.error();
    }
    if (!impl_->output_offer_ || impl_->output_offer_->id_ != *native_id || bytes > impl_->output_offer_->bytes_) {
        return http3_transport_status::invalid_state;
    }
    const auto offer = *std::exchange(impl_->output_offer_, std::nullopt);
    if (offer.kind_ != impl::output_kind::origin) {
        const int result = nghttp3_conn_add_write_offset(impl_->connection_.get(), *native_id, bytes);
        impl_->rethrow_callback_error();
        impl_->throw_if_no_memory(result);
        if (result != 0) {
            return impl_->transport_status_from(result);
        }
    }
    if ((*native_id & 2) != 0) {
        auto& unacked = *impl_->unidirectional_unacked(*native_id);
        if (offer.kind_ == impl::output_kind::origin) {
            impl_->control_output_.commit(bytes, unacked);
        } else if (impl_->control_stream_id_ == *native_id) {
            auto& pending = impl_->settings_output_.pending_;
            pending -= (std::min)(pending, bytes);
        }
        unacked += bytes;
    } else if (auto* stream = impl_->find_stream(*native_id)) {
        stream->committed_unacked_ += bytes;
        if (offer.kind_ == impl::output_kind::native_fin && bytes == offer.bytes_) {
            impl_->set_write_phase(*stream, impl::write_phase::fin_committed);
            impl_->refund_if_complete(*stream);
        }
    }
    return http3_transport_status::accepted;
}

http3_transport_status http3_connection::acknowledge_output(http_stream_id stream_id, std::uint64_t bytes) {
    const auto native_id = impl_->transport_stream_id(stream_id, {.write_ = true});
    if (!native_id) {
        return native_id.error();
    }
    std::uint64_t* unacked = nullptr;
    if ((*native_id & 2) != 0) {
        unacked = impl_->unidirectional_unacked(*native_id);
    } else if (auto* stream = impl_->find_stream(*native_id)) {
        unacked = &stream->committed_unacked_;
    }
    if (unacked == nullptr) {
        // The transport may report an ACK for a stream it already retired.
        return http3_transport_status::accepted;
    }
    if (bytes > *unacked) {
        return http3_transport_status::invalid_state;
    }
    const int result = impl_->control_stream_id_ == *native_id
        ? impl_->control_output_.acknowledge(impl_->connection_.get(), *native_id, bytes)
        : nghttp3_conn_add_ack_offset(impl_->connection_.get(), *native_id, bytes);
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    if (result == 0) {
        *unacked -= bytes;
        if (bytes != 0) {
            if (impl_->control_stream_id_ == *native_id) {
                impl_->progress_.mark_wake_all();
            } else if ((*native_id & 2) == 0) {
                impl_->progress_.mark_stream(stream_id);
            }
        }
    }
    return impl_->transport_status_from(result);
}

http3_transport_status http3_connection::block_stream(http_stream_id stream_id) noexcept {
    const auto native_id = impl_->transport_stream_id(stream_id, {.write_ = true});
    if (!native_id) {
        return native_id.error();
    }
    impl_->discard_output_offer(*native_id);
    if (impl_->control_stream_id_ == *native_id) {
        impl_->control_output_.block();
    }
    if (auto* stream = impl_->find_stream(*native_id)) {
        if (stream->write_phase_ == impl::write_phase::open) {
            impl_->set_write_phase(*stream, impl::write_phase::blocked);
        } else if (stream->write_phase_ == impl::write_phase::fin_ready) {
            impl_->set_write_phase(*stream, impl::write_phase::fin_blocked);
        }
    }
    nghttp3_conn_block_stream(impl_->connection_.get(), *native_id);
    return http3_transport_status::accepted;
}

http3_transport_status http3_connection::unblock_stream(http_stream_id stream_id) {
    const auto native_id = impl_->transport_stream_id(stream_id, {.write_ = true});
    if (!native_id) {
        return native_id.error();
    }
    if (impl_->control_stream_id_ == *native_id) {
        impl_->control_output_.unblock();
    }
    if (auto* stream = impl_->find_stream(*native_id)) {
        if (stream->write_phase_ == impl::write_phase::blocked) {
            impl_->set_write_phase(*stream, impl::write_phase::open);
        } else if (stream->write_phase_ == impl::write_phase::fin_blocked) {
            impl_->set_write_phase(*stream, impl::write_phase::fin_ready);
        }
    }
    const int result = nghttp3_conn_unblock_stream(impl_->connection_.get(), *native_id);
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    const auto status = impl_->transport_status_from(result);
    if (status == http3_transport_status::accepted) {
        if (impl_->control_stream_id_ == *native_id) {
            impl_->progress_.mark_wake_all();
        } else if ((*native_id & 2) == 0) {
            impl_->progress_.mark_stream(stream_id);
        }
    }
    return status;
}

http3_datagram_event::http3_datagram_event(http_stream_id stream_id, byte_view payload, bool own_bytes) :
    stream_id_(stream_id),
    payload_(payload) {
    if (!own_bytes) {
        return;
    }
    if (payload.size() > inline_capacity) {
        payload_.emplace<std::vector<std::byte>>(payload.begin(), payload.end());
        return;
    }
    auto& small = payload_.emplace<inline_payload>();
    small.size_ = static_cast<std::uint8_t>(payload.size());
    std::ranges::copy(payload, small.bytes_.begin());
}

http3_transport_result http3_connection::read_datagram(std::span<const std::byte> payload) & {
    if (impl_->connection_error_) {
        return {.status_ = http3_transport_status::closed, .error_code_ = impl_->connection_error_};
    }
    if (events_pending() && !impl_->packet_input_) {
        return {.status_ = http3_transport_status::events_pending};
    }
    const auto parsed = decode_quic_varint(payload);
    if (!impl_->local_settings_.enable_h3_datagram_ || !parsed || parsed->value_ > ((std::uint64_t{1} << 60) - 1)) {
        return impl_->fail(http3_error_code::datagram_error);
    }
    // RFC 9297 §2.1: an unopened stream can race the datagram, but the
    // server knows which streams its current QUIC credit permits.
    if (impl_->role_ == http_connection_role::server && parsed->value_ >= impl_->raw_header_inspector_.client_stream_limit()) {
        return impl_->fail(http3_error_code::id_error);
    }
    const auto id = parsed->value_ * 4;
    auto* stream = impl_->find_stream(static_cast<std::int64_t>(id));
    // RFC 9297 §§2–2.1: drop before the request is known and after FIN.
    // A known request without Datagram semantics is a stream error instead.
    if (!stream || !stream->read_open_on_transport() || !(impl_->role_ == http_connection_role::client ? stream->message_.head_submitted() : stream->message_.received_head())) {
        return {};
    }
    // A datagram can overtake the control stream, but once SETTINGS
    // arrives the sender must also have opted in (RFC 9297 §2.1.1).
    if (!impl_->peer_settings_) {
        impl_->datagram_before_settings_ = true;
    } else if (!impl_->peer_settings_->h3_datagram_) {
        return impl_->fail(http3_error_code::datagram_error);
    }
    // The server can indicate Capsule Protocol in its response alone. A
    // Datagram can overtake those HEADERS, including while QPACK is blocked.
    // Its association already rules out replay (RFC 9297 §§2.1, 3.4).
    if (impl_->role_ == http_connection_role::client) {
        impl_->note_response(*stream);
    }
    if (!stream->message_.supports_datagrams()) {
        if (stream->message_.defer_datagram_check()) {
            return {};
        }
        try {
            impl_->reject_received_message(*stream, http3_error_code::datagram_error);
        } catch (...) {
            (void)impl_->fail(http3_error_code::internal_error);
            throw;
        }
        if (impl_->connection_error_) {
            return {.status_ = http3_transport_status::protocol_error, .error_code_ = impl_->connection_error_};
        }
        return {};
    }
    // RFC 9297 §3.2: a failed CONNECT did not establish a Capsule
    // Protocol tunnel. Discard in-flight datagrams just like optimistic DATA.
    if (stream->message_.connect_rejected()) {
        return {};
    }
    const auto content = payload.subspan(parsed->encoded_bytes_);
    impl_->events_.push(http3_event(http3_datagram_event(id, content, impl_->own_data_events_)));
    return {};
}

http3_wire_settings http3_connection::local_settings() const noexcept {
    return impl_->wire_settings();
}

std::optional<http3_wire_settings> http3_connection::peer_settings() const noexcept {
    return impl_->peer_settings_;
}

bool http3_connection::header_block_in_progress() const noexcept {
    return !impl_->connection_error_ && impl_->active_header_blocks_ != 0;
}

std::uint64_t http3_connection::received_stream_progress() const noexcept {
    return impl_->received_stream_progress_;
}

void http3_connection::impl::retire_stream(std::int64_t stream_id) noexcept {
    if ((stream_id & 2) != 0) {
        raw_header_inspector_.erase_unidirectional(stream_id);
        return;
    }
    progress_.mark_stream(static_cast<http_stream_id>(stream_id));
    raw_header_inspector_.erase_bidirectional(stream_id);
    streams_.erase_with(stream_id, [this](stream_state& stream) noexcept {
        abandon_header_block(stream);
        set_write_phase(stream, write_phase::aborted);
    });
}
http3_transport_status http3_connection::close_stream(http_stream_id stream_id, std::optional<http3_error_code> receive_error, std::optional<http3_error_code> send_error) {
    const auto native_id = impl_->transport_stream_id(stream_id, {.read_ = receive_error.has_value(), .write_ = send_error.has_value()});
    if (!native_id) {
        return native_id.error();
    }
    if (!valid_stream_error(receive_error) || !valid_stream_error(send_error)) {
        return http3_transport_status::invalid_state;
    }
    if (!impl_->accept_peer_stream(*native_id)) {
        return http3_transport_status::protocol_error;
    }
    std::optional<std::size_t> retirement;
    if ((*native_id & 3) == 0) {
        const auto* stream = impl_->find_stream(*native_id);
        if (stream && stream->transport_retired_) {
            return http3_transport_status::accepted;
        }
        if (impl_->role_ == http_connection_role::server || !stream) {
            try {
                retirement = impl_->request_ids_.prepare(*native_id);
            } catch (const std::bad_alloc&) {
                (void)impl_->fail(http3_error_code::internal_error);
                throw;
            }
            if (!retirement) {
                return http3_transport_status::accepted;
            }
        }
    }
    impl_->discard_output_offer(*native_id);
    std::uint32_t flags = 0;
    if (receive_error) {
        // A reset can first be reported at retirement, even before nghttp3
        // has seen this stream. In that case there will be no close callback.
        auto* stream = impl_->find_stream(*native_id);
        if (!impl_->accept_peer_abort(*native_id, stream)) {
            return impl_->fail(http3_error_code::excessive_load).status_;
        }
        // close_stream2 normally cancels a blocked section, but defers a
        // response after FIN so it can be decoded later. An explicit reset
        // must abandon even that pending response (RFC 9204 §2.2.2.2).
        // STOP_SENDING can create client bookkeeping before submission.
        // Like abort_stream(), do not cancel QPACK for an unsent request.
        const bool client = impl_->role_ == http_connection_role::client;
        const bool read_open = stream ? stream->message_.read_open() && (!client || stream->message_.head_submitted()) : !client;
        const bool response_fin = client && stream && stream->received_fin_;
        if ((*native_id & 3) == 0 && read_open && (response_fin || !impl_->raw_header_inspector_.qpack_blocked(*native_id))) {
            const auto shutdown = impl_->apply_shutdown(*native_id, {.read_ = true});
            if (shutdown.status_ != http3_transport_status::accepted) {
                return shutdown.status_;
            }
        }
        flags |= NGHTTP3_STREAM_CLOSE_FLAG_RX_APP_ERROR_CODE_SET;
    }
    if (send_error) {
        flags |= NGHTTP3_STREAM_CLOSE_FLAG_TX_APP_ERROR_CODE_SET;
    }
    const int result = nghttp3_conn_close_stream2(impl_->connection_.get(), flags, *native_id, static_cast<std::uint64_t>(receive_error.value_or(http3_error_code::no_error)), static_cast<std::uint64_t>(send_error.value_or(http3_error_code::no_error)));
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    if (retirement && (result == 0 || result == NGHTTP3_ERR_STREAM_NOT_FOUND)) {
        impl_->request_ids_.commit(*native_id, *retirement);
    }
    if (result == NGHTTP3_ERR_STREAM_NOT_FOUND) {
        impl_->retire_stream(*native_id);
        return http3_transport_status::accepted;
    }
    if (result == 0) {
        // nghttp3 can defer stream_close2 until a complete response unblocks
        // (RFC 9204 §2.2.1). Keep its decoder and callback state until then.
        if (auto* stream = impl_->find_stream(*native_id)) {
            stream->transport_retired_ = true;
            impl_->mark_stream_write_aborted(*stream);
        }
    }
    return impl_->transport_status_from(result);
}

http3_transport_result http3_connection::impl::submit_final_goaway() {
    if (drain_.final_goaway_submitted()) {
        return {};
    }
    // RFC 9114 §5.2: GOAWAY rejects the indicated ID too. Once the last
    // request was delivered, no representable cutoff can include it.
    if (!request_ids_exhausted_) {
        const int result = nghttp3_conn_shutdown(connection_.get());
        rethrow_callback_error();
        throw_if_no_memory(result);
        if (result != 0) {
            return fail(result);
        }
    }
    drain_.mark_final_submitted();
    return {};
}

http3_transport_result http3_connection::impl::reply_to_goaway() {
    // A peer GOAWAY can arrive before the local control stream is bound.
    if (role_ == http_connection_role::server && drain_.peer_draining() && control_streams_bound()) {
        return submit_final_goaway();
    }
    return {};
}

http_submit_status http3_connection::begin_drain() {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    if (!impl_->control_streams_bound()) {
        return http_submit_status::invalid_state;
    }
    if (impl_->role_ == http_connection_role::client || impl_->drain_.peer_draining() || impl_->request_ids_exhausted_) {
        return finish_drain();
    }
    if (impl_->drain_.local_draining()) {
        return http_submit_status::accepted;
    }
    const int result = nghttp3_conn_submit_shutdown_notice(impl_->connection_.get());
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    const auto status = impl_->submit_status_from(result);
    if (status == http_submit_status::accepted) {
        impl_->drain_.mark_local_draining();
    }
    return status;
}

http_submit_status http3_connection::finish_drain() {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    if (!impl_->control_streams_bound()) {
        return http_submit_status::invalid_state;
    }
    if (impl_->submit_final_goaway().status_ != http3_transport_status::accepted) {
        return http_submit_status::closed;
    }
    impl_->drain_.mark_local_draining();
    return http_submit_status::accepted;
}

bool http3_connection::local_draining() const noexcept {
    return impl_->drain_.local_draining();
}

bool http3_connection::peer_draining() const noexcept {
    return impl_->drain_.peer_draining();
}

bool http3_connection::draining() const noexcept {
    return impl_->drain_.draining();
}

bool http3_connection::drain_final() const noexcept {
    return impl_->drain_.drain_final();
}

bool http3_connection::drained() const noexcept {
    if (impl_->connection_error_ || !drain_final() || !impl_->streams_.empty()) {
        return false;
    }
    if (!impl_->drain_.final_goaway_submitted()) {
        // Only a client draining at its peer's request owes no GOAWAY.
        return impl_->role_ == http_connection_role::client;
    }
    // nghttp3 counts idle PRIORITY_UPDATE targets as open streams. Wait
    // only for actual request bytes (including partial frame headers) and
    // for either endpoint's locally queued GOAWAY to reach the transport.
    if (impl_->role_ == http_connection_role::server && impl_->raw_header_inspector_.has_request_streams()) {
        return false;
    }
    return output_flushed(static_cast<http_stream_id>(*impl_->control_stream_id_));
}

std::optional<http3_error_code> http3_connection::connection_error() const noexcept {
    return impl_->connection_error_;
}

std::size_t http3_connection::live_native_memory_bytes() const noexcept {
    return impl_->memory_.live_bytes();
}

bool http3_connection::events_pending() const noexcept {
    return !impl_->events_.empty();
}

http3_connection::impl::stream_state* http3_connection::impl::stream_for_shutdown(std::int64_t stream_id) {
    if (auto* stream = find_stream(stream_id)) {
        return stream->transport_retired_ ? nullptr : stream;
    }
    if ((stream_id & 3) != 0) {
        return nullptr;
    }
    // Either endpoint can learn of termination before the request head.
    // Retain both directions until retirement, but never reopen a retired ID.
    try {
        if (role_ == http_connection_role::client ? !request_ids_.record(stream_id) : !request_ids_.available_slot(stream_id)) {
            return nullptr;
        }
        return &ensure_stream(stream_id);
    } catch (const std::bad_alloc&) {
        (void)fail(http3_error_code::internal_error);
        throw;
    }
}

http3_transport_status http3_connection::shutdown_stream_read(http_stream_id stream_id, std::optional<http3_error_code> peer_error) {
    const auto native_id = impl_->transport_stream_id(stream_id, {.read_ = true});
    if (!native_id) {
        return native_id.error();
    }
    if (!valid_stream_error(peer_error)) {
        return http3_transport_status::invalid_state;
    }
    if ((*native_id & 2) != 0) {
        // STOP_SENDING is not retirement. Preserve the type so that crossing
        // bytes on an ignored stream are discarded and credited, not parsed
        // as another stream header (RFC 9114 §6.2, RFC 9000 §3.5).
        auto& inspector = impl_->raw_header_inspector_;
        if (const auto error = inspector.inspect_fin(*native_id); error < 0) {
            return impl_->fail(error).status_;
        }
        if (!peer_error || inspector.unidirectional_finished(*native_id)) {
            return http3_transport_status::accepted;
        }
    }
    return impl_->shutdown_stream(*native_id, peer_error, http3_transport_action::reset_stream);
}

http3_transport_status http3_connection::shutdown_stream_write(http_stream_id stream_id, std::optional<http3_error_code> peer_error) {
    const auto native_id = impl_->transport_stream_id(stream_id, {.write_ = true});
    if (!native_id) {
        return native_id.error();
    }
    if (!valid_stream_error(peer_error)) {
        return http3_transport_status::invalid_state;
    }
    if ((*native_id & 2) != 0 && impl_->unidirectional_unacked(*native_id) != nullptr) {
        return impl_->fail(NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM).status_;
    }
    return impl_->shutdown_stream(*native_id, peer_error, http3_transport_action::stop_sending);
}

void http3_connection::set_max_client_streams_bidi(std::uint64_t max_streams) noexcept {
    if (impl_->role_ == http_connection_role::server && !impl_->connection_error_) {
        impl_->extend_client_stream_limit(max_streams);
    }
}

namespace detail {

http_multiplex_progress_view http_multiplex_progress_access::peek(const http3_connection& connection) noexcept {
    const auto& tracker = connection.impl_->progress_;
    return {.dirty_streams_ = tracker.dirty_streams(), .wake_all_ = tracker.wake_all()};
}

void http_multiplex_progress_access::clear(http3_connection& connection) noexcept {
    connection.impl_->progress_.clear();
}

bool http_multiplex_progress_access::receiving_headers(const http3_connection& connection, http_stream_id stream_id) noexcept {
    return connection.impl_->raw_header_inspector_.receiving_headers(static_cast<std::int64_t>(stream_id));
}

http3_connection http3_transport_access::make_server(const http3_server_options& options, std::uint64_t initial_client_stream_limit, const http3_codec_options& codec) {
    return http3_connection(http3_connection::impl::create(detail::http3_engine_options(options, initial_client_stream_limit), codec));
}

void http3_transport_access::begin_packet_input(http3_connection& connection) noexcept {
    connection.impl_->packet_input_ = true;
    connection.impl_->progress_.clear();
}

void http3_transport_access::end_packet_input(http3_connection& connection) noexcept {
    connection.impl_->packet_input_ = false;
}

void http3_transport_access::mark_early_data(http3_connection& connection, http_stream_id stream_id) {
    if (const auto native_id = detail::try_http3_stream_id(stream_id)) {
        connection.impl_->ensure_stream(*native_id).early_data_ = true;
    }
}

void http3_transport_access::mark_progress_wake_all(http3_connection& connection) noexcept {
    connection.impl_->progress_.mark_wake_all();
}

bool http3_transport_access::accept_peer_stream(http3_connection& connection, http_stream_id stream_id) noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    return native_id && connection.impl_->accept_peer_stream(*native_id);
}

bool http3_transport_access::can_send_datagram(const http3_connection& connection, http_stream_id stream_id) noexcept {
    return connection.impl_->can_send_datagram(stream_id);
}

bool http3_transport_access::can_flush_datagram(const http3_connection& connection, http_stream_id stream_id) noexcept {
    return connection.impl_->can_flush_datagram(stream_id);
}

void http3_transport_access::remember_peer_settings(http3_connection& connection, http3_wire_settings settings) noexcept {
    connection.impl_->remembered_settings_ = settings;
}

bool http3_transport_access::events_pending(const http3_connection& connection) noexcept {
    return !connection.impl_->events_.empty();
}

void http3_transport_access::rethrow_if_failed(http3_connection& connection) {
    connection.impl_->rethrow_callback_error();
}

std::size_t http3_transport_access::count_accepted_data(http3_connection& connection, const http3_stream_output& output, std::size_t bytes) noexcept {
    return connection.impl_->count_accepted_data(output, bytes);
}

}  // namespace detail

}  // namespace ruvia
