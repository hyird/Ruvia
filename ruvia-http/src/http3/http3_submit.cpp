#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <nghttp3/nghttp3.h>

#include "fields/http_field_text.h"
#include "http3/http3_connection_impl.h"
#include "message/http_stream_end.h"
#include "multiplexed/http_binary_fields.h"
#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_binary_submission.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/detail/http_priority_text.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/quic_varint.h"
#include "ruvia/websocket_client_handshake.h"

namespace ruvia {

template class detail::http_stream_submission<http3_connection>;

void http3_connection::impl::body_output::append(byte_view bytes, outbound_bytes* owner) {
    const auto count = bytes.size();
    if (owner != nullptr) {
        chunks_.adopt(std::move(*owner));
    } else {
        const auto dst = chunks_.append_copy(count);
        std::memcpy(dst.data(), bytes.data(), count);
    }
    pending_bytes_ += count;
}

void http3_connection::impl::body_output::discard_unprovided(outbound_bytes* restore) noexcept {
    while (chunks_.has_unprovided()) {
        auto& last = chunks_.pending_tail();
        pending_bytes_ -= last.bytes().size();
        // A failed resume has exactly one new chunk: the reader had stalled
        // for lack of data. Give an adopted payload back before unlinking it.
        if (restore != nullptr) {
            *restore = std::move(last).take_owner();
        }
        chunks_.pop_back();
    }
}

byte_view http3_connection::impl::body_output::provide() & noexcept {
    return chunks_.provide().bytes();
}

void http3_connection::impl::body_output::acknowledge(std::uint64_t bytes) {
    const auto released = bytes;
    while (bytes != 0) {
        const auto* current = chunks_.in_flight();
        if (current == nullptr) {
            throw std::logic_error(chunks_.has_unprovided() ? "nghttp3 acknowledged unprovided body data" : "nghttp3 acknowledged excess body data");
        }
        const auto remaining = current->bytes().size() - ack_offset_;
        if (bytes < remaining) {
            ack_offset_ += static_cast<std::size_t>(bytes);
            break;
        }
        bytes -= remaining;
        chunks_.pop_front();
        ack_offset_ = 0;
    }
    pending_bytes_ -= static_cast<std::size_t>(released);
}

int http3_connection::impl::acked_stream_data_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t bytes, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        auto* stream_ptr = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream_ptr == nullptr || bytes == 0) {
            return;
        }
        // acknowledge_output marks progress once for the whole QUIC ACK,
        // which can release several DATA buffers in separate callbacks.
        stream_ptr->body_.acknowledge(bytes);
    });
}

nghttp3_ssize http3_connection::impl::read_body_callback(nghttp3_conn*, std::int64_t, nghttp3_vec* vectors, std::size_t vector_count, std::uint32_t* flags, void*, void* stream_user_data) noexcept {
    auto& stream = *static_cast<stream_state*>(stream_user_data);
    if (stream.write_aborted()) {
        return NGHTTP3_ERR_WOULDBLOCK;
    }
    std::size_t count = 0;
    while (count < vector_count && stream.body_.has_unprovided()) {
        const auto bytes = stream.body_.provide();
        vectors[count++] = {
            const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(bytes.data())),
            bytes.size(),
        };
    }
    if (stream.message_.send_ended() && !stream.body_.has_unprovided()) {
        *flags |= NGHTTP3_DATA_FLAG_EOF;
        if (stream.reader_ == reader_phase::trailers) {
            *flags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
        }
    } else if (count == 0) {
        stream.reader_ = reader_phase::stalled;
        return NGHTTP3_ERR_WOULDBLOCK;
    }
    return static_cast<nghttp3_ssize>(count);
}

tl::expected<http3_connection::impl::stream_state*, http_response_head_error> http3_connection::impl::response_submission_stream(http_stream_id stream_id) noexcept {
    if (!control_streams_bound()) {
        return tl::unexpected(http_response_head_error::invalid_state);
    }
    auto* stream = find_outbound_stream(stream_id);
    if (stream == nullptr) {
        return tl::unexpected(http_response_head_error::closed);
    }
    return stream;
}

tl::expected<void, http_response_head_error> http3_connection::impl::response_head_result(int result) {
    throw_if_no_memory(result);
    if (result == 0) {
        return {};
    }
    if (result == NGHTTP3_ERR_INVALID_ARGUMENT) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    const auto status = transport_status_from(result);
    return tl::unexpected(status == http3_transport_status::invalid_state && result != NGHTTP3_ERR_STREAM_NOT_FOUND ? http_response_head_error::invalid_state : http_response_head_error::closed);
}

namespace {

// Even a fully indexed section needs a HEADERS type and length, two QPACK
// prefix bytes and a byte per field (RFC 9114 §7.1, RFC 9204 §4.5).
[[nodiscard]] std::uint64_t minimum_headers_size(std::size_t field_count) noexcept {
    const auto section = 2 + field_count;
    return 1 + quic_varint_size(section) + section;
}

}  // namespace

tl::expected<void, http_response_head_error> http3_connection::impl::submit_interim_fields(stream_state& stream, std::span<const nghttp3_nv> fields) {
    // RFC 9114 §4.1: leave room for at least a final :status on this stream.
    const auto minimum = minimum_headers_size(fields.size());
    if (minimum + minimum_headers_size(1) > stream.response_wire_budget_) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    auto submitted = response_head_result(nghttp3_conn_submit_info(connection_.get(), stream.id_, fields.data(), fields.size()));
    if (submitted) {
        stream.response_wire_budget_ -= minimum;
    }
    return submitted;
}

tl::expected<void, http_response_head_error> http3_connection::impl::submit_response_fields(stream_state& stream, std::span<const nghttp3_nv> fields, http_stream_end end_stream) {
    const nghttp3_data_reader reader{.read_data = read_body_callback};
    return response_head_result(nghttp3_conn_submit_response(connection_.get(), stream.id_, fields.data(), fields.size(), http_stream_ends(end_stream) ? nullptr : &reader));
}

bool http3_connection::impl::data_length_fits(std::optional<std::uint64_t> length, std::size_t field_count, std::uint64_t wire_budget) const noexcept {
    // RFC 9000 §19.8 limits the whole sending direction, not each message.
    const auto minimum = minimum_headers_size(field_count);
    if (minimum > wire_budget) {
        return false;
    }
    const auto available = wire_budget - minimum;
    if (!length || *length <= available / 3) {
        return true;  // Even one DATA frame per byte fits this lower bound.
    }
    if (*length > available) {
        return false;
    }
    // A DATA payload must already be queued when nghttp3 writes its length.
    // Count whole headers, including the last partial frame (RFC 9000 §16).
    const auto budget = available - *length;
    const auto limit = (std::min<std::uint64_t>)(*length, local_settings_.max_stream_output_bytes_);
    const auto width = quic_varint_size(limit);
    if (width == 1) {
        return (*length - 1) / limit < budget / 2;
    }
    const auto capacity = [](std::size_t bytes) {
        return (std::uint64_t{1} << (8 * bytes - 2)) - 1;
    };
    const auto header = 1 + width;
    const auto smaller = 1 + width / 2;
    // Only the widest class is capped by the queue. Trading `smaller`
    // wide frames for `header` of the next class costs exactly the same
    // framing bytes. For each residue, only the more efficient end wins.
    const bool prefer_wide = limit > capacity(width / 2) * header / smaller;
    const auto max_wide = budget / header;
    for (std::size_t i = 0; i < smaller && i <= max_wide; ++i) {
        const auto wide = prefer_wide ? max_wide - i : i;
        if (wide > (*length - 1) / limit) {
            return true;
        }
        auto remaining = *length - wide * limit;
        auto spare = budget - wide * header;
        // Uncapped classes are greedy: one wider frame carries more than
        // any smaller frames that fit in its header cost (5, 3 or 2 bytes).
        for (auto bytes = width / 2; bytes != 0; bytes /= 2) {
            const auto frames = spare / (1 + bytes);
            const auto payload = capacity(bytes);
            if (frames > (remaining - 1) / payload) {
                return true;
            }
            remaining -= frames * payload;
            spare %= 1 + bytes;
        }
    }
    return false;
}

std::uint64_t http3_connection::impl::outbound_field_limit() const noexcept {
    const auto peer_limit = peer_settings_ ? peer_settings_->max_field_section_size_ : (remembered_settings_ ? remembered_settings_->max_field_section_size_ : (std::numeric_limits<std::uint64_t>::max)());
    return (std::min<std::uint64_t>)(max_http_header_bytes, peer_limit);
}

void http3_connection::impl::schedule_response(stream_state& stream, const std::optional<http_priority_fields>& overrides) {
    nghttp3_pri priority{};
    if (overrides && nghttp3_conn_get_stream_priority2(connection_.get(), &priority, stream.id_) == 0) {
        detail::apply_http_binary_response_priority(priority, *overrides);
        throw_if_no_memory(nghttp3_conn_set_server_stream_priority(connection_.get(), stream.id_, &priority));
    }
}

http3_connection::impl::stream_state* http3_connection::impl::find_outbound_stream(http_stream_id stream_id) noexcept {
    const auto native_id = transport_stream_id(stream_id, {.write_ = true});
    auto* stream = native_id ? find_stream(*native_id) : nullptr;
    // QUIC may already have consumed the request ID before submission.
    // Its shutdown record has no native request writer (RFC 9114 §4.1).
    if (!stream || stream->write_aborted() || (role_ == http_connection_role::client && !stream->message_.head_submitted())) {
        return nullptr;
    }
    return stream;
}

int http3_connection::impl::resume_body_stream(stream_state& stream) noexcept {
    // Only NGHTTP3_ERR_WOULDBLOCK suspends the pull source. An active reader
    // will see further DATA and EOF on its next pull without a scheduler hit.
    if (stream.reader_ == reader_phase::stalled) {
        const int result = nghttp3_conn_resume_stream(connection_.get(), stream.id_);
        if (result != 0) {
            return result;
        }
        stream.reader_ = reader_phase::ready;
    }
    if (stream.write_phase_ == write_phase::blocked) {
        // Both a resume and a trailer submission can schedule frames without
        // transport credit. Leave them queued until unblock_stream().
        nghttp3_conn_block_stream(connection_.get(), stream.id_);
    }
    return 0;
}

http_finish_status http3_connection::impl::end_body_stream(stream_state& stream, std::span<const nghttp3_nv> trailers) {
    if (!trailers.empty()) {
        const int result = nghttp3_conn_submit_trailers(connection_.get(), stream.id_, trailers.data(), trailers.size());
        throw_if_no_memory(result);
        if (result != 0) {
            (void)transport_status_from(result);
            return http_finish_status::closed;
        }
    }
    // Resume schedules a future pull. Do not commit EOF on a failed resume.
    const int result = resume_body_stream(stream);
    throw_if_no_memory(result);
    if (result != 0) {
        (void)fail(result);
        return http_finish_status::closed;
    }
    stream.message_.commit_data(0, http_stream_end::end_stream);
    if (!trailers.empty()) {
        stream.reader_ = reader_phase::trailers;
    }
    return http_finish_status::accepted;
}

std::optional<std::size_t> http3_connection::impl::request_id_history::available_slot(std::int64_t id) const noexcept {
    if (id >= next_) {
        return gaps_.size();
    }
    const auto it = std::ranges::lower_bound(gaps_, id, {}, &gap::last_);
    if (it == gaps_.end() || id < it->first_) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(it - gaps_.begin());
}

std::optional<std::size_t> http3_connection::impl::request_id_history::prepare(std::int64_t id) {
    // Reserve a new or split gap before the irreversible native operation.
    const auto index = available_slot(id);
    if (index && (id > next_ || (id < next_ && id != gaps_[*index].first_ && id != gaps_[*index].last_))) {
        detail::reserve_geometric(gaps_, gaps_.size() + 1);
    }
    return index;
}

void http3_connection::impl::request_id_history::commit(std::int64_t id, std::size_t index) noexcept {
    if (id >= next_) {
        if (id > next_) {
            gaps_.push_back({next_, id - 4});
        }
        next_ = id + 4;
        return;
    }
    auto it = gaps_.begin() + static_cast<std::ptrdiff_t>(index);
    if (it->first_ == it->last_) {
        gaps_.erase(it);
    } else if (id == it->first_) {
        it->first_ += 4;
    } else if (id == it->last_) {
        it->last_ -= 4;
    } else {
        const auto last = std::exchange(it->last_, id - 4);
        gaps_.insert(it + 1, gap{id + 4, last});
    }
}

bool http3_connection::impl::request_id_history::record(std::int64_t id) {
    // QUIC can reset a stream in Ready, before any HEADERS (RFC 9000 §3.1).
    const auto slot = prepare(id);
    if (!slot) {
        return false;
    }
    commit(id, *slot);
    return true;
}

http_submit_status http3_connection::impl::submit_request_head(http_stream_id stream_id, const http_request_head_view& request, std::span<const http_header> offer) {
    if (connection_error_) {
        return http_submit_status::closed;
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (role_ != http_connection_role::client || !control_streams_bound() || !native_id || (*native_id & 3) != 0) {
        return http_submit_status::invalid_state;
    }
    if (drain_.draining()) {
        return http_submit_status::closed;
    }
    auto extended_connect = http_submit_status::accepted;
    if (request.protocol_) {
        const auto& settings = peer_settings_ ? peer_settings_ : remembered_settings_;
        if (!settings) {
            extended_connect = http_submit_status::peer_settings_pending;
        } else if (!settings->enable_connect_protocol_) {
            extended_connect = http_submit_status::peer_capability_unavailable;
        }
    }
    detail::binary_request_plan plan(request, http_protocol_version::http3, offer);
    if (const auto status = plan.prepare(outbound_field_limit(), local_settings_.request_target_policy_, extended_connect); status != http_submit_status::accepted) {
        return status;
    }
    const auto slot = request_ids_.prepare(*native_id);
    if (!slot) {
        return http_submit_status::invalid_state;
    }
    outbound_fields fields;
    fields.prepare_request(plan);
    if (!data_length_fits(plan.declared_length_, fields.nv().size())) {
        return http_submit_status::invalid_message;
    }
    const auto [stream, inserted] = streams_.try_emplace(*native_id, *native_id);
    if (!inserted) {
        return http_submit_status::invalid_state;
    }
    const auto nv = fields.nv();
    const nghttp3_data_reader reader{.read_data = read_body_callback};
    const int result = nghttp3_conn_submit_request(connection_.get(), *native_id, nv.data(), nv.size(), plan.ends_with_head_ ? nullptr : &reader, stream);
    if (result != 0) {
        // Only a request created the slot. Roll it back before propagating a native failure.
        streams_.erase(*native_id);
    }
    throw_if_no_memory(result);
    if (result != 0) {
        return submit_status_from(result);
    }
    request_ids_.commit(*native_id, *slot);
    stream->message_.send_request_head(plan);
    return http_submit_status::accepted;
}

http_submit_status http3_connection::submit_request_head(http_stream_id stream_id, const http_request_head_view& request) {
    return impl_->submit_request_head(stream_id, request);
}

http_submit_status http3_connection::submit_websocket_request_head(http_stream_id stream_id, const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) {
    return impl_->submit_request_head(stream_id, detail::make_websocket_connect_head_view(scheme, authority, target, headers, source), negotiation.request_fields());
}

http_data_submit_result http3_connection::submit_data_impl(http_stream_id stream_id, byte_view bytes, outbound_bytes* owned_bytes, http_stream_end end_stream) {
    const bool fin = detail::checked_stream_ends(end_stream);
    auto* stream = impl_->find_outbound_stream(stream_id);
    if (stream == nullptr) {
        return {.status_ = http_data_submit_status::closed};
    }
    const auto status = stream->message_.check_data(bytes.size(), fin);
    if (status != http_data_submit_status::complete) {
        return {.status_ = status};
    }
    if (bytes.empty()) {
        if (!fin) {
            return {};
        }
        return {.status_ = impl_->end_body_stream(*stream) == http_finish_status::accepted ? http_data_submit_status::complete : http_data_submit_status::closed};
    }
    const auto limit = impl_->local_settings_.max_stream_output_bytes_;
    const auto budget = limit - stream->body_.pending_bytes();
    const auto accepted = (std::min)(bytes.size(), budget);
    if (accepted == 0) {
        return {.status_ = http_data_submit_status::backpressured};
    }
    const bool complete = accepted == bytes.size();
    auto* owner = complete ? owned_bytes : nullptr;
    stream->body_.append(bytes.first(accepted), owner);
    if (stream->reader_ == impl::reader_phase::stalled) {
        const int result = impl_->resume_body_stream(*stream);
        if (result != 0) {
            stream->body_.discard_unprovided(owner);
            impl_->throw_if_no_memory(result);
            (void)impl_->transport_status_from(result);
            return {.status_ = http_data_submit_status::closed};
        }
        impl_->throw_if_no_memory(result);
    }
    stream->message_.commit_data(accepted, complete ? end_stream : http_stream_end::keep_open);
    return {.consumed_bytes_ = accepted, .status_ = complete ? http_data_submit_status::complete : http_data_submit_status::backpressured};
}

http_data_submit_result http3_connection::submit_data(http_stream_id stream_id, std::string_view bytes, http_stream_end end_stream) {
    return submit_data_impl(stream_id, as_bytes(bytes), nullptr, end_stream);
}

http_data_submit_result http3_connection::submit_data_owned(http_stream_id stream_id, outbound_bytes&& bytes, http_stream_end end_stream) {
    // Moving an inline string already copies it. Copy straight into the
    // pending run instead; only a separate allocation needs an owner.
    const auto view = bytes.bytes();
    auto* owner = detail::address_within_range(view.data(), &bytes, sizeof(bytes)) ? nullptr : &bytes;
    return submit_data_impl(stream_id, view, owner, end_stream);
}

std::size_t http3_connection::unacknowledged_data_bytes(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return 0;
    }
    const auto* stream = impl_->find_stream(*native_id);
    return stream == nullptr ? 0 : stream->body_.pending_bytes();
}

bool http3_connection::output_flushed(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return true;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (stream != nullptr) {
        if (stream->write_aborted()) {
            return true;
        }
        if (stream->body_.has_unprovided() || (stream->message_.send_ended() && stream->write_phase_ != impl::write_phase::fin_committed)) {
            return false;
        }
    }
    if (impl_->control_stream_id_ == *native_id && !impl_->control_output_.flushed()) {
        return false;
    }
    return !impl_->connection_error_ && nghttp3_conn_is_stream_flushed(impl_->connection_.get(), *native_id) != 0;
}

std::size_t http3_connection::available_output_bytes(http_stream_id stream_id) const noexcept {
    const auto* stream = impl_->find_outbound_stream(stream_id);
    if (stream == nullptr || !stream->message_.data_allowed()) {
        return 0;
    }
    return impl_->local_settings_.max_stream_output_bytes_ - stream->body_.pending_bytes();
}

std::optional<http3_datagram_prefix> http3_connection::datagram_prefix(http_stream_id stream_id) const noexcept {
    if (!impl_->can_send_datagram(stream_id)) {
        return std::nullopt;
    }
    // A live QUIC stream's quarter ID always fits the eight-byte prefix.
    http3_datagram_prefix prefix;
    prefix.size_ = *encode_quic_varint(mutable_byte_view(prefix.bytes_), stream_id / 4);
    return prefix;
}

http_submit_status http3_connection::submit_origin_advertisement(argument_list<std::string_view> origins) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    if (impl_->role_ != http_connection_role::server || !impl_->control_streams_bound() || drain_final()) {
        return http_submit_status::invalid_state;
    }
    return impl_->control_output_.queue(origins.span(), impl_->local_settings_.max_stream_output_bytes_);
}

http_submit_status http3_connection::submit_priority_update(http_stream_id stream_id, http_priority_fields fields) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (impl_->role_ != http_connection_role::client || !impl_->control_streams_bound() || !native_id || (*native_id & 3) != 0) {
        return http_submit_status::invalid_state;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (!stream) {
        // A retired request remains closed, unlike a never-submitted ID.
        return impl_->request_ids_.available_slot(*native_id) ? http_submit_status::invalid_state : http_submit_status::closed;
    }
    // QUIC FIN ends scheduling even when QPACK still blocks the response.
    if (!stream->message_.head_submitted() || !stream->read_open_on_transport()) {
        return http_submit_status::closed;
    }
    const auto encoded = detail::http_priority_text(fields);
    const int result = nghttp3_conn_set_client_stream_priority(impl_->connection_.get(), *native_id, reinterpret_cast<const std::uint8_t*>(encoded.data()), encoded.size());
    impl_->throw_if_no_memory(result);
    return impl_->submit_status_from(result);
}

std::optional<http_priority> http3_connection::stream_priority(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (impl_->connection_error_ || impl_->role_ != http_connection_role::server || !native_id || (*native_id & 3) != 0) {
        return std::nullopt;
    }
    nghttp3_pri pri{};
    if (nghttp3_conn_get_stream_priority2(impl_->connection_.get(), &pri, *native_id) != 0) {
        return std::nullopt;
    }
    const auto urgency = http_priority_urgency::try_from_value(pri.urgency);
    if (!urgency) {
        return std::nullopt;
    }
    return http_priority{*urgency, pri.inc != 0};
}

}  // namespace ruvia
