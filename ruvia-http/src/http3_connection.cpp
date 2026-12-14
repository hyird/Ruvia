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

#include "http3_connection_impl.h"
#include "http_advertisement_payload.h"
#include "http_c_library_memory.h"
#include "http_field_validation.h"
#include "ruvia/byte_view.h"
#include "ruvia/quic_varint.h"

namespace ruvia {

std::size_t http3_stream_output::byte_size() const noexcept {
    std::size_t total = 0;
    for (std::size_t index = 0; index < buffer_count_; ++index) {
        total += buffers_[index].size();
    }
    return total;
}

namespace {

[[nodiscard]] detail::http3_received_data_ledger& create_checked_credit_ledger(http_connection_role role, const detail::http3_engine_options& options) {
    constexpr auto max_qpack_setting = (std::min)(quic_varint_max, static_cast<std::uint64_t>((std::numeric_limits<std::size_t>::max)()));
    if (options.max_field_section_size_ == 0 || options.max_concurrent_streams_ == 0 || options.max_stream_output_bytes_ == 0 || options.max_native_memory_bytes_ == 0 || options.max_field_section_size_ > quic_varint_max || options.qpack_max_dtable_capacity_ > max_qpack_setting || options.qpack_blocked_streams_ > max_qpack_setting || !detail::is_valid_http_request_target_policy(options.request_target_policy_)) {
        throw std::invalid_argument("invalid HTTP/3 connection options");
    }
    if (!options.origins_.empty()) {
        if (role != http_connection_role::server) {
            throw std::invalid_argument("HTTP/3 client cannot advertise origins");
        }
        const auto payload_size = http_origin_payload_size(options.origins_, 16384);
        if (!payload_size) {
            throw std::invalid_argument("invalid HTTP/3 initial ORIGIN advertisement");
        }
    }
    return *detail::http_received_data_target::create<detail::http3_received_data_ledger>(options.received_data_credit_sink_, options.received_data_credit_context_);
}

}  // namespace

http3_connection::impl::impl(http_connection_role role, const detail::http3_engine_options& options, std::uint64_t initial_client_stream_limit, detail::http_c_library_memory* shared_memory) :
    role_(role),
    max_field_section_size_(options.max_field_section_size_),
    max_stream_output_bytes_(options.max_stream_output_bytes_),
    enable_connect_protocol_(options.enable_connect_protocol_),
    own_data_events_(options.own_data_events_),
    enable_h3_datagram_(options.enable_h3_datagram_),
    request_target_policy_(options.request_target_policy_),
    frame_observer_(options.frame_observer_),
    field_observer_(options.field_observer_),
    observer_context_(options.observer_context_),
    credit_ledger_(create_checked_credit_ledger(role, options)) {
    if (shared_memory != nullptr) {
        memory_ = shared_memory;
    } else {
        owned_memory_.emplace(options.max_native_memory_bytes_, false, options.memory_);
        memory_ = &*owned_memory_;
    }
    memory_table_ = detail::make_c_library_mem_table<nghttp3_mem>(*memory_);
    if (!options.origins_.empty()) {
        const auto payload_size = http_origin_payload_size(options.origins_, 16384);
        initial_origin_payload_.resize(*payload_size);
        (void)encode_http_origin_payload(as_writable_bytes(std::span<char>(initial_origin_payload_)), options.origins_);
        initial_origin_vec_ = {
            .base = reinterpret_cast<std::uint8_t*>(initial_origin_payload_.data()),
            .len = initial_origin_payload_.size(),
        };
    }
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
        value.recv_origin = recv_origin_callback;
        value.end_origin = end_origin_callback;
        value.stream_close2 = stream_close_callback;
        value.recv_settings2 = recv_settings_callback;
        return value;
    }();

    nghttp3_settings settings;
    nghttp3_settings_default(&settings);
    settings.max_field_section_size = options.max_field_section_size_;
    settings.qpack_max_dtable_capacity = static_cast<std::size_t>(options.qpack_max_dtable_capacity_);
    settings.qpack_encoder_max_dtable_capacity = static_cast<std::size_t>(options.qpack_max_dtable_capacity_);
    settings.qpack_blocked_streams = static_cast<std::size_t>(options.qpack_blocked_streams_);
    settings.enable_connect_protocol = options.enable_connect_protocol_ ? 1 : 0;
    settings.h3_datagram = options.enable_h3_datagram_ ? 1 : 0;
    if (!options.origins_.empty()) {
        settings.origin_list = &initial_origin_vec_;
    }

    nghttp3_conn* raw_connection = nullptr;
    const int result = role == http_connection_role::client ? nghttp3_conn_client_new(&raw_connection, &callbacks, &settings, &memory_table_, this) : nghttp3_conn_server_new(&raw_connection, &callbacks, &settings, &memory_table_, this);
    if (result != 0) {
        if (result == NGHTTP3_ERR_NOMEM) {
            memory_->rethrow_allocation_failure();
        }
        memory_->rethrow_if_failed();
        throw std::runtime_error("failed to create nghttp3 connection");
    }
    connection_.reset(raw_connection);
    nghttp3_conn_set_max_concurrent_streams(connection_.get(), options.max_concurrent_streams_);
    if (role == http_connection_role::server) {
        nghttp3_conn_set_max_client_streams_bidi(connection_.get(), initial_client_stream_limit);
    }
}

http3_connection::impl::~impl() {
    if (active_header_blocks_ != 0) {
        streams_.for_each([this](stream_state& stream) noexcept {
            abandon_header_block(stream);
        });
    }
    // Queued events still own credits; they are destroyed after the sink
    // is detached, like every credit that outlives the codec.
    credit_ledger_.ledger_.detach();
    connection_.reset();
}

http3_transport_result http3_connection::impl::fail(int library_error) noexcept {
    active_header_blocks_ = 0;
    progress_.mark_wake_all();
    if (!connection_error_) {
        connection_error_ = static_cast<http3_error_code>(nghttp3_err_infer_quic_app_error_code(library_error));
    }
    return {.status_ = http3_transport_status::protocol_error, .error_code_ = connection_error_};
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
    if (result == NGHTTP3_ERR_NOMEM) {
        connection_error_ = http3_error_code::internal_error;
        progress_.mark_wake_all();
        memory_->rethrow_allocation_failure();
    }
    if (memory_->failed()) {
        connection_error_ = http3_error_code::internal_error;
        progress_.mark_wake_all();
        memory_->rethrow_if_failed();
    }
}

void http3_connection::impl::rethrow_callback_error() {
    if (callback_error_) {
        connection_error_ = http3_error_code::internal_error;
        progress_.mark_wake_all();
        auto error = std::exchange(callback_error_, {});
        std::rethrow_exception(error);
    }
    if (memory_->failed()) {
        connection_error_ = http3_error_code::internal_error;
        progress_.mark_wake_all();
        memory_->rethrow_if_failed();
    }
}

http3_connection::impl::active_header_block& http3_connection::impl::acquire_header_block(stream_state& stream) {
    active_header_block* block = nullptr;
    if (!inline_header_block_.has_value()) {
        block = &inline_header_block_.emplace();
        block->inline_slot_ = true;
    } else {
        auto allocated = std::make_unique<active_header_block>();
        allocated->inline_slot_ = false;
        block = allocated.release();
    }
    stream.building_header_ = block;
    ++active_header_blocks_;
    return *block;
}

void http3_connection::impl::abandon_header_block(stream_state& stream) noexcept {
    if (auto* block = std::exchange(stream.building_header_, nullptr)) {
        if (block->inline_slot_) {
            inline_header_block_.reset();
        } else {
            std::unique_ptr<active_header_block>{block}.reset();
        }
        --active_header_blocks_;
    }
}

void http3_connection::impl::abort_stream_read(std::int64_t stream_id, stream_state& stream) {
    abandon_header_block(stream);
    stream.read_aborted_ = true;
    if (input_stream_id_.has_value()) {
        deferred_read_shutdowns_.push_back(stream_id);
        return;
    }
    suppress_transport_callbacks_ = true;
    const int result = nghttp3_conn_shutdown_stream_read(connection_.get(), stream_id);
    suppress_transport_callbacks_ = false;
    throw_if_no_memory(result);
    if (result != 0) {
        (void)fail(result);
    }
}

void http3_connection::impl::reset_drained_events(bool preserve_packet_events) noexcept {
    if (event_offset_ >= events_.size() && (!preserve_packet_events || !packet_input_)) {
        events_.clear();
        event_offset_ = 0;
    }
}

http3_connection::http3_connection(http_connection_role role, const detail::http3_engine_options& options, std::uint64_t initial_client_stream_limit, detail::http_c_library_memory* shared_memory) :
    impl_(std::make_unique<impl>(role, options, initial_client_stream_limit, shared_memory)) {}

http3_connection http3_connection::client(http3_client_options options) {
    return http3_connection(http_connection_role::client,
        detail::http3_engine_options{
            .max_field_section_size_ = options.max_field_section_size_,
            .max_concurrent_streams_ = options.max_concurrent_streams_,
            .qpack_max_dtable_capacity_ = options.qpack_max_dtable_capacity_,
            .qpack_blocked_streams_ = options.qpack_blocked_streams_,
            .max_stream_output_bytes_ = options.max_stream_output_bytes_,
            .enable_connect_protocol_ = false,
            .enable_h3_datagram_ = options.enable_h3_datagram_,
            .own_data_events_ = options.own_data_events_,
            .received_data_credit_sink_ = options.received_data_credit_sink_,
            .received_data_credit_context_ = options.received_data_credit_context_,
            .frame_observer_ = options.frame_observer_,
            .field_observer_ = options.field_observer_,
            .observer_context_ = options.observer_context_,
            .request_target_policy_ = options.request_target_policy_,
            .memory_ = options.memory_,
            .max_native_memory_bytes_ = options.max_native_memory_bytes_,
        },
        0);
}

http3_connection http3_connection::server(http3_server_options options) {
    return http3_connection(http_connection_role::server,
        detail::http3_engine_options{
            .max_field_section_size_ = options.max_field_section_size_,
            .max_concurrent_streams_ = options.max_concurrent_streams_,
            .qpack_max_dtable_capacity_ = options.qpack_max_dtable_capacity_,
            .qpack_blocked_streams_ = options.qpack_blocked_streams_,
            .max_stream_output_bytes_ = options.max_stream_output_bytes_,
            .enable_connect_protocol_ = options.enable_connect_protocol_,
            .enable_h3_datagram_ = options.enable_h3_datagram_,
            .own_data_events_ = options.own_data_events_,
            .origins_ = options.origins_.view(),
            .received_data_credit_sink_ = options.received_data_credit_sink_,
            .received_data_credit_context_ = options.received_data_credit_context_,
            .frame_observer_ = options.frame_observer_,
            .field_observer_ = options.field_observer_,
            .observer_context_ = options.observer_context_,
            .request_target_policy_ = options.request_target_policy_,
            .memory_ = options.memory_,
            .max_native_memory_bytes_ = options.max_native_memory_bytes_,
        },
        options.max_concurrent_streams_);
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
    if (impl_->control_streams_bound_ || !native_control || !native_encoder || !native_decoder || *native_control == *native_encoder || *native_control == *native_decoder || *native_encoder == *native_decoder) {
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
    impl_->control_streams_bound_ = true;
    if (impl_->role_ == http_connection_role::server && impl_->peer_draining_ && !impl_->final_goaway_submitted_) {
        const int shutdown_result = nghttp3_conn_shutdown(impl_->connection_.get());
        impl_->throw_if_no_memory(shutdown_result);
        if (shutdown_result != 0) {
            impl_->connection_error_ = http3_error_code::internal_error;
            return impl_->transport_status_from(shutdown_result);
        }
        impl_->final_goaway_submitted_ = true;
    }
    return http3_transport_status::accepted;
}

http3_transport_result http3_connection::read_stream(http_stream_id stream_id, std::span<const std::byte> bytes, http_stream_end end_stream, std::uint64_t ts_nanoseconds) & {
    if (end_stream != http_stream_end::keep_open && end_stream != http_stream_end::end_stream) {
        throw std::invalid_argument("invalid HTTP/3 stream end");
    }
    const bool pending_events = impl_->event_offset_ < impl_->events_.size();
    if (pending_events && !impl_->packet_input_) {
        return {.status_ = http3_transport_status::events_pending};
    }
    if (impl_->connection_error_) {
        return {.status_ = http3_transport_status::closed, .error_code_ = impl_->connection_error_};
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return {.status_ = http3_transport_status::invalid_state};
    }
    impl_->reset_drained_events();
    impl_->observe_frames(*native_id, bytes);
    if (impl_->role_ == http_connection_role::server) {
        impl_->priority_scanner_.scan(*native_id, bytes, impl_->progress_);
    }
    impl_->input_stream_id_ = *native_id;
    const auto result = nghttp3_conn_read_stream2(impl_->connection_.get(), *native_id, reinterpret_cast<const std::uint8_t*>(bytes.data()), bytes.size(), http_stream_ends(end_stream) ? 1 : 0, ts_nanoseconds);
    impl_->input_stream_id_.reset();
    if (!impl_->deferred_read_shutdowns_.empty()) {
        if (impl_->callback_error_ || result < 0) {
            impl_->deferred_read_shutdowns_.clear();
        } else {
            impl_->suppress_transport_callbacks_ = true;
            int shutdown_result = 0;
            for (const auto aborted_id : impl_->deferred_read_shutdowns_) {
                const int r = nghttp3_conn_shutdown_stream_read(impl_->connection_.get(), aborted_id);
                if (r != 0) {
                    shutdown_result = r;
                    break;
                }
            }
            impl_->suppress_transport_callbacks_ = false;
            impl_->deferred_read_shutdowns_.clear();
            impl_->rethrow_callback_error();
            impl_->throw_if_no_memory(shutdown_result);
            if (shutdown_result != 0) {
                return impl_->fail(shutdown_result);
            }
        }
    }
    impl_->rethrow_callback_error();
    if (result < 0) {
        impl_->throw_if_no_memory(static_cast<int>(result));
        return impl_->fail(static_cast<int>(result));
    }
    // A peer that sent GOAWAY opens no further streams (RFC 9114 §5.2), so a
    // server queues its directional final GOAWAY immediately without a round trip.
    if (impl_->role_ == http_connection_role::server && impl_->peer_draining_ && !impl_->final_goaway_submitted_ && impl_->control_streams_bound_) {
        const int shutdown_result = nghttp3_conn_shutdown(impl_->connection_.get());
        impl_->throw_if_no_memory(shutdown_result);
        if (shutdown_result == 0) {
            impl_->final_goaway_submitted_ = true;
        }
    }
    return {.credit_bytes_ = static_cast<std::size_t>(result)};
}

std::optional<http3_event> http3_connection::next_event() & {
    if (impl_->event_offset_ == impl_->events_.size()) {
        return std::nullopt;
    }
    return std::move(impl_->events_[impl_->event_offset_++]);
}

void http3_connection::rethrow_if_failed() {
    impl_->rethrow_callback_error();
}

http3_transport_result http3_connection::peek_output(std::size_t max_bytes, http3_stream_output& output) {
    impl_->output_offer_.reset();
    if (impl_->connection_error_) {
        return {.status_ = http3_transport_status::closed, .error_code_ = impl_->connection_error_};
    }
    output.stream_id_ = 0;
    output.buffer_count_ = 0;
    output.fin_ = false;
    if (impl_->bare_fins_.has_unblocked()) {
        for (const auto candidate_id : impl_->bare_fins_.stream_ids()) {
            const auto* candidate = impl_->find_stream(candidate_id);
            if (candidate != nullptr && candidate->bare_fin_offered_ && !candidate->transport_write_blocked_) {
                impl_->output_offer_.emplace(candidate_id, 0, true);
                output.stream_id_ = static_cast<http_stream_id>(candidate_id);
                output.fin_ = true;
                return {};
            }
        }
    }
    if (impl_->control_stream_id_) {
        if (const auto result = impl_->control_output_.peek(impl_->connection_.get(), *impl_->control_stream_id_, max_bytes, output)) {
            if (result->status_ == http3_transport_status::accepted) {
                impl_->output_offer_.emplace(*impl_->control_stream_id_, output.byte_size(), false);
            }
            return *result;
        }
    }

    std::array<nghttp3_vec, 16> vectors;
    std::int64_t stream_id = -1;
    int fin = 0;
    const auto result = nghttp3_conn_writev_stream(impl_->connection_.get(), &stream_id, &fin, vectors.data(), vectors.size());
    impl_->rethrow_callback_error();
    if (result < 0) {
        impl_->throw_if_no_memory(static_cast<int>(result));
        return impl_->fail(static_cast<int>(result));
    }
    if (stream_id == -1) {
        return {.status_ = http3_transport_status::would_block};
    }

    std::size_t available = 0;
    for (nghttp3_ssize index = 0; index < result; ++index) {
        if (vectors[static_cast<std::size_t>(index)].len > (std::numeric_limits<std::size_t>::max)() - available) {
            return impl_->fail(NGHTTP3_ERR_H3_INTERNAL_ERROR);
        }
        available += vectors[static_cast<std::size_t>(index)].len;
    }
    if (available != 0 && max_bytes == 0) {
        return {.status_ = http3_transport_status::would_block};
    }
    const auto offered = (std::min)(available, max_bytes);
    std::size_t remaining = offered;
    for (nghttp3_ssize index = 0; index < result && remaining != 0; ++index) {
        const auto& vector = vectors[static_cast<std::size_t>(index)];
        const auto count = (std::min)(vector.len, remaining);
        if (count != 0) {
            output.buffers_[output.buffer_count_++] = {reinterpret_cast<const std::byte*>(vector.base), count};
            remaining -= count;
        }
    }
    output.stream_id_ = static_cast<http_stream_id>(stream_id);
    output.fin_ = fin != 0 && offered == available;
    impl_->output_offer_.emplace(stream_id, offered, output.fin_);
    if (output.fin_ && offered == 0) {
        // nghttp3 unschedules an empty FIN as soon as writev exposes it.
        // Keep it eligible for another peek until QUIC accepts it.
        auto& stream = *impl_->find_stream(stream_id);
        if (!stream.bare_fin_offered_) {
            impl_->bare_fins_.add(stream_id, stream.transport_write_blocked_);
            stream.bare_fin_offered_ = true;
        }
    }
    return {};
}

http3_transport_status http3_connection::commit_output(http_stream_id stream_id, std::size_t bytes) {
    const auto native_id = impl_->transport_stream_id(stream_id);
    if (!native_id) {
        return native_id.error();
    }
    if (!impl_->output_offer_ || impl_->output_offer_->id_ != *native_id || bytes > impl_->output_offer_->bytes_) {
        return http3_transport_status::invalid_state;
    }
    const auto offer = *std::exchange(impl_->output_offer_, std::nullopt);
    int result = 0;
    try {
        if (impl_->control_stream_id_ == *native_id) {
            result = impl_->control_output_.commit(impl_->connection_.get(), *native_id, bytes);
        } else {
            result = nghttp3_conn_add_write_offset(impl_->connection_.get(), *native_id, bytes);
        }
    } catch (...) {
        impl_->connection_error_ = http3_error_code::internal_error;
        throw;
    }
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    if (result == 0) {
        if (auto* progress = impl_->find_send_progress(*native_id)) {
            progress->committed_unacked_ += bytes;
            if (offer.fin_ && bytes == offer.bytes_) {
                progress->fin_committed_ = true;
                if (auto* stream = impl_->find_stream(*native_id)) {
                    impl_->forget_bare_fin(*native_id, *stream);
                }
            }
        }
    }
    return impl_->transport_status_from(result);
}

http3_transport_status http3_connection::acknowledge_output(http_stream_id stream_id, std::uint64_t bytes) {
    const auto native_id = impl_->transport_stream_id(stream_id);
    if (!native_id) {
        return native_id.error();
    }
    auto* progress = impl_->find_send_progress(*native_id);
    if (progress == nullptr) {
        // The transport may report an ACK for a stream it already retired.
        return http3_transport_status::accepted;
    }
    if (bytes > progress->committed_unacked_) {
        return http3_transport_status::invalid_state;
    }
    const int result = impl_->control_stream_id_ == *native_id
        ? impl_->control_output_.acknowledge(impl_->connection_.get(), *native_id, bytes)
        : nghttp3_conn_add_ack_offset(impl_->connection_.get(), *native_id, bytes);
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    if (result == 0) {
        progress->committed_unacked_ -= bytes;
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
    const auto native_id = impl_->transport_stream_id(stream_id);
    if (!native_id) {
        return native_id.error();
    }
    impl_->discard_output_offer(*native_id);
    if (impl_->control_stream_id_ == *native_id) {
        impl_->control_output_.block();
    }
    if (auto* stream = impl_->find_stream(*native_id)) {
        if (!stream->transport_write_blocked_) {
            stream->transport_write_blocked_ = true;
            if (stream->bare_fin_offered_) {
                impl_->bare_fins_.on_blocked();
            }
        }
    }
    nghttp3_conn_block_stream(impl_->connection_.get(), *native_id);
    return http3_transport_status::accepted;
}

http3_transport_status http3_connection::unblock_stream(http_stream_id stream_id) {
    const auto native_id = impl_->transport_stream_id(stream_id);
    if (!native_id) {
        return native_id.error();
    }
    if (impl_->control_stream_id_ == *native_id) {
        impl_->control_output_.unblock();
    }
    if (auto* stream = impl_->find_stream(*native_id)) {
        if (stream->transport_write_blocked_) {
            stream->transport_write_blocked_ = false;
            if (stream->bare_fin_offered_) {
                impl_->bare_fins_.on_unblocked();
            }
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

http3_transport_result http3_connection::read_datagram(std::span<const std::byte> payload) & {
    if (impl_->connection_error_) {
        return {.status_ = http3_transport_status::closed, .error_code_ = impl_->connection_error_};
    }
    if (events_pending() && !impl_->packet_input_) {
        return {.status_ = http3_transport_status::events_pending};
    }
    impl_->reset_drained_events();
    const auto parsed = decode_quic_varint(payload);
    if (!impl_->enable_h3_datagram_ || !parsed || parsed->value_ > ((std::uint64_t{1} << 60) - 1)) {
        impl_->connection_error_ = http3_error_code::datagram_error;
        impl_->progress_.mark_wake_all();
        return {.status_ = http3_transport_status::protocol_error, .error_code_ = impl_->connection_error_};
    }
    const auto id = parsed->value_ * 4;
    const auto* stream = impl_->find_stream(static_cast<std::int64_t>(id));
    if (stream != nullptr && !stream->read_aborted_ && (stream->received_head_ || (impl_->role_ == http_connection_role::client && stream->head_submitted()))) {
        const auto content = payload.subspan(parsed->encoded_bytes_);
        if (impl_->own_data_events_) {
            impl_->publish(http3_datagram_event(id, std::vector<std::byte>(content.begin(), content.end())));
        } else {
            impl_->publish(http3_datagram_event(id, content));
        }
    }
    return {};
}

std::optional<http3_peer_settings> http3_connection::peer_settings() const noexcept {
    return impl_->peer_settings_;
}

bool http3_connection::header_block_in_progress() const noexcept {
    return !impl_->connection_error_ && impl_->active_header_blocks_ != 0;
}

std::uint64_t http3_connection::received_stream_progress() const noexcept {
    return impl_->received_stream_progress_;
}

void http3_connection::mark_early_data(http_stream_id stream_id) {
    if (const auto native_id = detail::try_http3_stream_id(stream_id)) {
        impl_->ensure_stream(*native_id).early_data_ = true;
    }
}

void http3_connection::remember_peer_settings(http3_peer_settings settings) noexcept {
    impl_->remembered_settings_ = settings;
}

http3_transport_status http3_connection::close_stream(http_stream_id stream_id, std::optional<http3_error_code> receive_error, std::optional<http3_error_code> send_error) {
    const auto native_id = impl_->transport_stream_id(stream_id);
    if (!native_id) {
        return native_id.error();
    }
    impl_->reset_drained_events(true);
    impl_->discard_output_offer(*native_id);
    std::uint32_t flags = 0;
    if (receive_error) {
        flags |= NGHTTP3_STREAM_CLOSE_FLAG_RX_APP_ERROR_CODE_SET;
    }
    if (send_error) {
        flags |= NGHTTP3_STREAM_CLOSE_FLAG_TX_APP_ERROR_CODE_SET;
    }
    const int result = nghttp3_conn_close_stream2(impl_->connection_.get(), flags, *native_id, static_cast<std::uint64_t>(receive_error.value_or(http3_error_code::no_error)), static_cast<std::uint64_t>(send_error.value_or(http3_error_code::no_error)));
    std::erase_if(impl_->frame_scanners_, [native_id = *native_id](const auto& entry_value) noexcept {
        return entry_value.stream_id_ == native_id;
    });
    impl_->priority_scanner_.forget_stream(*native_id);
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    if (result == 0 || result == NGHTTP3_ERR_STREAM_NOT_FOUND) {
        if ((*native_id & 2) == 0) {
            impl_->progress_.mark_stream(stream_id);
        }
        if (auto* stream = impl_->streams_.find(*native_id)) {
            impl_->abandon_header_block(*stream);
            impl_->forget_bare_fin(*native_id, *stream);
            impl_->streams_.erase(*native_id);
        }
        return http3_transport_status::accepted;
    }
    return impl_->transport_status_from(result);
}

http_submit_status http3_connection::begin_drain() {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    if (!impl_->control_streams_bound_) {
        return http_submit_status::invalid_state;
    }
    if (impl_->role_ == http_connection_role::client || impl_->peer_draining_) {
        return finish_drain();
    }
    if (impl_->local_draining_) {
        return http_submit_status::accepted;
    }
    const int result = nghttp3_conn_submit_shutdown_notice(impl_->connection_.get());
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    const auto status = impl_->submit_status_from(result);
    impl_->local_draining_ = status == http_submit_status::accepted;
    return status;
}

http_submit_status http3_connection::finish_drain() {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    if (!impl_->control_streams_bound_) {
        return http_submit_status::invalid_state;
    }
    if (impl_->local_drain_final_ || impl_->final_goaway_submitted_) {
        impl_->local_drain_final_ = true;
        impl_->local_draining_ = true;
        return http_submit_status::accepted;
    }
    const int result = nghttp3_conn_shutdown(impl_->connection_.get());
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    const auto status = impl_->submit_status_from(result);
    if (status == http_submit_status::accepted) {
        impl_->final_goaway_submitted_ = true;
        impl_->local_drain_final_ = true;
        impl_->local_draining_ = true;
    }
    return status;
}

bool http3_connection::local_draining() const noexcept {
    return impl_->local_draining_;
}

bool http3_connection::peer_draining() const noexcept {
    return impl_->peer_draining_;
}

bool http3_connection::draining() const noexcept {
    return impl_->local_draining_ || impl_->peer_draining_;
}

bool http3_connection::drain_final() const noexcept {
    return impl_->local_drain_final_ || impl_->peer_draining_;
}

bool http3_connection::drained() const noexcept {
    if (impl_->connection_error_ || !drain_final() || !impl_->streams_.empty()) {
        return false;
    }
    if (impl_->role_ == http_connection_role::server) {
        return impl_->final_goaway_submitted_ && impl_->control_output_.flushed() && nghttp3_conn_is_drained2(impl_->connection_.get()) != 0;
    }
    return true;
}

std::optional<http3_error_code> http3_connection::connection_error() const noexcept {
    return impl_->connection_error_;
}

std::size_t http3_connection::live_native_memory_bytes() const noexcept {
    return impl_->memory_->live_bytes();
}

void http3_connection::begin_packet_input() noexcept {
    impl_->packet_input_ = true;
    impl_->progress_.clear();
}

void http3_connection::end_packet_input() noexcept {
    impl_->packet_input_ = false;
}

bool http3_connection::events_pending() const noexcept {
    return impl_->event_offset_ < impl_->events_.size();
}

http3_connection::impl::stream_state* http3_connection::impl::stream_for_shutdown(std::int64_t stream_id) {
    if (auto* stream = find_stream(stream_id)) {
        return stream;
    }
    if (role_ != http_connection_role::server || (stream_id & 3) != 0) {
        return nullptr;
    }
    // Transport termination can arrive before nghttp3 starts decoding the
    // request. Keep it with the stream until close_stream() retires it.
    try {
        return &ensure_stream(stream_id);
    } catch (const std::bad_alloc&) {
        connection_error_ = http3_error_code::internal_error;
        throw;
    }
}

http3_transport_status http3_connection::shutdown_stream_read(http_stream_id stream_id, std::optional<http3_error_code> peer_error) {
    const auto native_id = impl_->transport_stream_id(stream_id);
    if (!native_id) {
        return native_id.error();
    }
    const auto peer_uni = impl_->role_ == http_connection_role::client ? 3 : 2;
    if ((*native_id & 3) == peer_uni) {
        // Its receive half is the entire stream. Let nghttp3 distinguish
        // recognized critical streams from ignored unidirectional streams.
        if (const auto status = close_stream(stream_id, std::nullopt, std::nullopt); status != http3_transport_status::accepted) {
            return status;
        }
    }
    bool write_open = false;
    if (auto* stream = impl_->stream_for_shutdown(*native_id)) {
        impl_->abandon_header_block(*stream);
        stream->read_aborted_ = true;
        impl_->progress_.mark_stream(stream_id);
        if (!stream->abort_source_) {
            stream->abort_source_ = peer_error.has_value() ? http_stream_close_source::peer : http_stream_close_source::local;
        }
        write_open = stream->write_open_on_transport();
    }
    impl_->suppress_transport_callbacks_ = true;
    const int result = nghttp3_conn_shutdown_stream_read(impl_->connection_.get(), *native_id);
    impl_->suppress_transport_callbacks_ = false;
    impl_->rethrow_callback_error();
    impl_->throw_if_no_memory(result);
    if (result != 0) {
        return impl_->transport_status_from(result);
    }
    return impl_->publish_peer_termination(*native_id, peer_error, http3_transport_action::reset_stream, {.write_ = write_open});
}

http3_transport_status http3_connection::shutdown_stream_write(http_stream_id stream_id, std::optional<http3_error_code> peer_error) {
    const auto native_id = impl_->transport_stream_id(stream_id);
    if (!native_id) {
        return native_id.error();
    }
    if ((*native_id & 2) != 0 && impl_->find_send_progress(*native_id) != nullptr) {
        return impl_->fail(NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM).status_;
    }
    bool read_open = false;
    if (auto* stream = impl_->stream_for_shutdown(*native_id)) {
        impl_->abort_stream_write(*native_id, *stream);
        impl_->progress_.mark_stream(stream_id);
        if (!stream->abort_source_) {
            stream->abort_source_ = peer_error.has_value() ? http_stream_close_source::peer : http_stream_close_source::local;
        }
        read_open = stream->read_open_on_transport();
    } else {
        nghttp3_conn_shutdown_stream_write(impl_->connection_.get(), *native_id);
    }
    impl_->rethrow_callback_error();
    return impl_->publish_peer_termination(*native_id, peer_error, http3_transport_action::stop_sending, {.read_ = read_open});
}

void http3_connection::set_max_client_streams_bidi(std::uint64_t max_streams) noexcept {
    if (impl_->role_ == http_connection_role::server && !impl_->connection_error_) {
        nghttp3_conn_set_max_client_streams_bidi(impl_->connection_.get(), max_streams);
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

}  // namespace detail

}  // namespace ruvia
