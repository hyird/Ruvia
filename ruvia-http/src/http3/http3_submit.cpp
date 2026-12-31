#include <algorithm>
#include <array>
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

#include "http3/http3_connection_impl.h"
#include "message/http_response_framing.h"
#include "multiplexed/http_binary_fields.h"
#include "multiplexed/http_binary_message.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/quic_varint.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_handshake_common.h"
#include "websocket/websocket_negotiation.h"

namespace ruvia {
namespace {

using http3_field_list = detail::http_binary_field_section<nghttp3_nv, NGHTTP3_NV_FLAG_NEVER_INDEX, NGHTTP3_NV_FLAG_NO_COPY_NAME>;

}  // namespace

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
        stream_ptr->body_.acknowledge(bytes);
        self.progress_.mark_stream(static_cast<http_stream_id>(stream_id));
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
    if (stream.body_finished() && !stream.body_.has_unprovided()) {
        *flags |= NGHTTP3_DATA_FLAG_EOF;
        if (stream.send_phase_ == send_phase::trailers_ended) {
            *flags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
        }
    }
    if (count == 0 && !stream.body_finished()) {
        stream.send_phase_ = send_phase::body_stalled;
        return NGHTTP3_ERR_WOULDBLOCK;
    }
    return static_cast<nghttp3_ssize>(count);
}

http_submit_status http3_connection::impl::submit_head(stream_state& stream, std::span<const nghttp3_nv> fields, head_content content) {
    const nghttp3_data_reader reader{.read_data = read_body_callback};
    const auto* data_reader = content.ends_with_head_ ? nullptr : &reader;
    const int result = role_ == http_connection_role::client ? nghttp3_conn_submit_request(connection_.get(), stream.id_, fields.data(), fields.size(), data_reader, &stream) : nghttp3_conn_submit_response(connection_.get(), stream.id_, fields.data(), fields.size(), data_reader);
    if (result == 0) {
        stream.send_phase_ = content.ends_with_head_ ? send_phase::head_ended : send_phase::body_open;
        if (!content.ends_with_head_ && content.content_length_) {
            stream.local_content_ = detail::http_local_content_state(content.content_length_);
        }
    } else if (role_ == http_connection_role::client) {
        // Only a request created the slot. Roll it back before propagating a native failure.
        streams_.erase(stream.id_);
    }
    throw_if_no_memory(result);
    return submit_status_from(result);
}

tl::expected<http3_connection::impl::stream_state*, http_response_head_error> http3_connection::impl::response_submission_stream(http_stream_id stream_id, std::optional<http_status_code> final_status) noexcept {
    const auto native_id = transport_stream_id(stream_id);
    if (!native_id) {
        return tl::unexpected(http_response_head_error::closed);
    }
    if (role_ != http_connection_role::server || !control_streams_bound()) {
        return tl::unexpected(http_response_head_error::invalid_state);
    }
    auto* stream = find_stream(*native_id);
    if (stream == nullptr || stream->write_aborted()) {
        return tl::unexpected(http_response_head_error::closed);
    }
    if (!stream->received_head() || stream->head_submitted() || (final_status.has_value() && final_status->is_successful() && stream->is_connect_request())) {
        return tl::unexpected(http_response_head_error::invalid_state);
    }
    return stream;
}

http_response_head_error http3_connection::impl::head_error_from(http_submit_status status) noexcept {
    return status == http_submit_status::invalid_state || status == http_submit_status::invalid_message ? http_response_head_error::invalid_message : http_response_head_error::closed;
}

std::uint64_t http3_connection::impl::outbound_field_limit() const noexcept {
    const auto peer_limit = peer_settings_ ? peer_settings_->max_field_section_size_ : (remembered_settings_ ? remembered_settings_->max_field_section_size_ : (std::numeric_limits<std::uint64_t>::max)());
    return (std::min)(max_field_section_size_, peer_limit);
}

std::optional<http_response_head_error> http3_connection::impl::submit_final_response(stream_state& stream, const http_response& response, const detail::http_binary_response_head_plan& plan, std::optional<std::time_t> generated_date) {
    http3_field_list fields;
    if (!fields.prepare_response(response, plan.fields_, outbound_field_limit(), generated_date)) {
        return http_response_head_error::invalid_message;
    }
    const auto status = submit_head(stream, fields.nv(), {.ends_with_head_ = http_stream_ends(plan.end_stream_), .content_length_ = plan.data_length()});
    if (status != http_submit_status::accepted) {
        return head_error_from(status);
    }
    if (!response.status().is_successful()) {
        stream.reject_connect_tunnel();
    }
    if (const auto overrides = detail::parse_http_binary_response_priority(response.headers())) {
        nghttp3_pri priority{};
        if (nghttp3_conn_get_stream_priority2(connection_.get(), &priority, stream.id_) == 0) {
            detail::apply_http_binary_response_priority(priority, *overrides);
            const int priority_result = nghttp3_conn_set_server_stream_priority(connection_.get(), stream.id_, &priority);
            throw_if_no_memory(priority_result);
        }
    }
    return std::nullopt;
}

tl::expected<http3_connection::impl::stream_state*, http3_connection::impl::content_submission_block> http3_connection::impl::content_submission_stream(std::int64_t stream_id) {
    if (connection_error_) {
        return tl::unexpected(content_submission_block::closed);
    }
    auto* stream = find_stream(stream_id);
    if (stream == nullptr || stream->write_aborted()) {
        return tl::unexpected(content_submission_block::closed);
    }
    if (!stream->body_open()) {
        throw std::logic_error("HTTP/3 stream content is not open");
    }
    if (role_ == http_connection_role::client && !stream->is_connect_request()) {
        if (stream->request_continue_gate_.pending()) {
            return tl::unexpected(content_submission_block::expectation_pending);
        }
        if (stream->request_continue_gate_.canceled()) {
            return tl::unexpected(content_submission_block::closed);
        }
    }
    return stream;
}

tl::expected<http3_connection::impl::stream_state*, http_finish_status> http3_connection::impl::finishable_stream(std::int64_t stream_id) {
    const auto submission = content_submission_stream(stream_id);
    if (!submission) {
        if (submission.error() == content_submission_block::expectation_pending) {
            throw std::logic_error("HTTP/3 stream is awaiting 100-continue");
        }
        return tl::unexpected(http_finish_status::closed);
    }
    auto* stream = *submission;
    if (!stream->local_content_.length_complete()) {
        return tl::unexpected(http_finish_status::invalid_message);
    }
    return stream;
}

http_finish_status http3_connection::impl::finish_status_from(int result) noexcept {
    return transport_status_from(result) == http3_transport_status::accepted ? http_finish_status::accepted : http_finish_status::closed;
}

int http3_connection::impl::resume_body_stream(stream_state& stream, bool resume_reader) noexcept {
    // Only NGHTTP3_ERR_WOULDBLOCK suspends the pull source. An active reader
    // will see further DATA and EOF on its next pull without a scheduler hit.
    if (resume_reader) {
        const int result = nghttp3_conn_resume_stream(connection_.get(), stream.id_);
        if (result != 0) {
            return result;
        }
        if (stream.send_phase_ == send_phase::body_stalled) {
            stream.send_phase_ = send_phase::body_open;
        }
    }
    if (stream.write_phase_ == write_phase::blocked) {
        // Both a resume and a trailer submission can schedule frames without
        // transport credit. Leave them queued until unblock_stream().
        nghttp3_conn_block_stream(connection_.get(), stream.id_);
    }
    return 0;
}

http_finish_status http3_connection::impl::end_body_stream(stream_state& stream) {
    const auto previous_phase = stream.send_phase_;
    const bool was_stalled = previous_phase == send_phase::body_stalled;
    stream.send_phase_ = send_phase::body_ended;
    const int result = resume_body_stream(stream, was_stalled);
    if (result != 0) {
        stream.send_phase_ = previous_phase;
    }
    throw_if_no_memory(result);
    return finish_status_from(result);
}

template <typename trailers_type>
http_finish_status http3_connection::impl::submit_trailers(http_stream_id stream_id, const trailers_type& trailers) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    const auto validated = finishable_stream(*native_id);
    if (!validated) {
        return validated.error();
    }
    auto& stream = **validated;
    if ((role_ == http_connection_role::client && stream.is_connect_request()) || stream.tunnel_active()) {
        return http_finish_status::invalid_message;
    }
    http3_field_list fields;
    if (!fields.prepare_trailers(trailers, outbound_field_limit())) {
        return http_finish_status::invalid_message;
    }
    const auto nv = fields.nv();
    const int result = nghttp3_conn_submit_trailers(connection_.get(), *native_id, nv.data(), nv.size());
    throw_if_no_memory(result);
    if (result != 0) {
        return finish_status_from(result);
    }
    const bool was_stalled = stream.body_reader_blocked();
    stream.send_phase_ = send_phase::trailers_ended;
    const int resume_result = resume_body_stream(stream, was_stalled);
    throw_if_no_memory(resume_result);
    if (resume_result != 0) {
        return finish_status_from(resume_result);
    }
    return http_finish_status::accepted;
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
    detail::binary_request_plan plan(request, offer);
    if (const auto status = plan.prepare(outbound_field_limit(), request_target_policy_, extended_connect); status != http_submit_status::accepted) {
        return status;
    }
    http3_field_list fields;
    fields.prepare_request(plan);
    const auto [stream, inserted] = streams_.try_emplace(*native_id, *native_id);
    if (!inserted) {
        return http_submit_status::invalid_state;
    }
    stream->request_method_ = plan.method_;
    stream->request_continue_gate_.begin(request.expectation_);
    return submit_head(*stream, fields.nv(), {.ends_with_head_ = plan.ends_with_head_, .content_length_ = plan.declared_length_});
}

http_submit_status http3_connection::submit_request_head(http_stream_id stream_id, const http_request_head_view& request) {
    return impl_->submit_request_head(stream_id, request);
}

http_submit_status http3_connection::submit_websocket_request_head(http_stream_id stream_id, const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) {
    return impl_->submit_request_head(stream_id, detail::make_websocket_connect_head_view(scheme, authority, target, headers, source), negotiation.request_fields());
}

http_data_submit_result http3_connection::submit_data_impl(http_stream_id stream_id, byte_view bytes, outbound_bytes* owned_bytes, http_stream_end end_stream) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return {.status_ = http_data_submit_status::closed};
    }
    const auto submission = impl_->content_submission_stream(*native_id);
    if (!submission) {
        return {.status_ = submission.error() == impl::content_submission_block::expectation_pending ? http_data_submit_status::expectation_pending : http_data_submit_status::closed};
    }
    auto* stream = *submission;
    const bool ending = http_stream_ends(end_stream);
    if (bytes.empty()) {
        if (!ending) {
            return {};
        }
        // A FIN ends the send half without submitting content, even on a
        // CONNECT whose tunnel DATA is not yet allowed.
        if (!stream->local_content_.length_complete()) {
            return {.status_ = http_data_submit_status::invalid_message};
        }
        return {.status_ = impl_->end_body_stream(*stream) == http_finish_status::accepted ? http_data_submit_status::complete : http_data_submit_status::closed};
    }
    if (!stream->data_allowed(impl_->role_)) {
        throw std::logic_error("HTTP/3 stream content is not allowed");
    }
    if (!stream->local_content_.accepts(bytes.size(), end_stream)) {
        return {.status_ = http_data_submit_status::invalid_message};
    }
    const auto limit = impl_->max_stream_output_bytes_;
    const auto budget = limit - stream->body_.pending_bytes();
    const auto accepted = (std::min)(bytes.size(), budget);
    if (accepted == 0) {
        return {.status_ = http_data_submit_status::backpressured};
    }
    const bool complete = accepted == bytes.size();
    auto* owner = complete ? owned_bytes : nullptr;
    stream->body_.append(bytes.first(accepted), owner);
    if (stream->body_reader_blocked()) {
        const int result = impl_->resume_body_stream(*stream, true);
        if (result != 0) {
            stream->body_.discard_unprovided(owner);
            impl_->throw_if_no_memory(result);
            (void)impl_->transport_status_from(result);
            return {.status_ = http_data_submit_status::closed};
        }
        impl_->throw_if_no_memory(result);
    }
    if (complete && ending) {
        stream->send_phase_ = impl::send_phase::body_ended;
    }
    stream->local_content_.commit(accepted);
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

http_request_content_release_status http3_connection::release_request_content(http_stream_id stream_id) noexcept {
    if (impl_->connection_error_) {
        return http_request_content_release_status::closed;
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_request_content_release_status::closed;
    }
    auto* stream = impl_->find_stream(*native_id);
    if (stream == nullptr || stream->write_aborted()) {
        return http_request_content_release_status::closed;
    }
    if (impl_->role_ != http_connection_role::client) {
        return http_request_content_release_status::not_pending;
    }
    return stream->request_continue_gate_.release();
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
        const bool fin_pending = stream->send_phase_ == impl::send_phase::head_ended || stream->body_finished();
        if (stream->body_.has_unprovided() || (fin_pending && stream->write_phase_ != impl::write_phase::fin_committed)) {
            return false;
        }
    }
    if (impl_->control_stream_id_ == *native_id && !impl_->control_output_.flushed()) {
        return false;
    }
    return !impl_->connection_error_ && nghttp3_conn_is_stream_flushed(impl_->connection_.get(), *native_id) != 0;
}

std::size_t http3_connection::available_output_bytes(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return 0;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (impl_->connection_error_ || stream == nullptr || !stream->body_open() || !stream->data_allowed(impl_->role_) || !stream->request_continue_gate_.open()) {
        return 0;
    }
    return impl_->max_stream_output_bytes_ - stream->body_.pending_bytes();
}

http_finish_status http3_connection::finish_stream(http_stream_id stream_id) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    const auto validated = impl_->finishable_stream(*native_id);
    if (!validated) {
        return validated.error();
    }
    return impl_->end_body_stream(**validated);
}

http_finish_status http3_connection::finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers) {
    if (impl_->role_ != http_connection_role::client) {
        throw std::logic_error("HTTP/3 server stream has no request to finish");
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    const auto validated = impl_->finishable_stream(*native_id);
    if (!validated) {
        return validated.error();
    }
    if ((*validated)->is_connect_request()) {
        throw std::logic_error("HTTP/3 tunnel stream is not open for finishing request");
    }
    if (trailers.empty()) {
        return impl_->end_body_stream(**validated);
    }
    return impl_->submit_trailers(stream_id, trailers.span());
}

tl::expected<http_buffered_response_write_plan, http_response_head_error> http3_connection::submit_response_head(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date) {
    const auto stream = impl_->response_submission_stream(stream_id, response.status());
    if (!stream) {
        return tl::unexpected(stream.error());
    }
    const auto head_plan_result = detail::plan_http_binary_buffered_response_head((*stream)->request_method_, write_plan, response);
    if (!head_plan_result) {
        return tl::unexpected(head_plan_result.error());
    }
    if (const auto error = impl_->submit_final_response(**stream, response, *head_plan_result, generated_date)) {
        return tl::unexpected(*error);
    }
    return write_plan;
}

tl::expected<http_response_stream_commit_plan, http_response_head_error> http3_connection::submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent, std::optional<std::time_t> generated_date) {
    const auto stream = impl_->response_submission_stream(stream_id, response.status());
    if (!stream) {
        return tl::unexpected(stream.error());
    }
    const auto prepared = detail::prepare_http_binary_streaming_response_head((*stream)->request_method_, std::move(response), trailer_intent);
    if (!prepared) {
        return tl::unexpected(prepared.error());
    }
    if (const auto error = impl_->submit_final_response(**stream, prepared->head_.response(), prepared->plan_, generated_date)) {
        return tl::unexpected(*error);
    }
    return prepared->head_.commit_plan();
}

http_submit_status http3_connection::submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::closed;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (impl_->role_ != http_connection_role::server || stream == nullptr) {
        return stream == nullptr ? http_submit_status::closed : http_submit_status::invalid_state;
    }
    if (stream->write_aborted()) {
        return http_submit_status::closed;
    }
    if (!impl_->control_streams_bound() || !stream->received_head() || stream->head_submitted()) {
        return http_submit_status::invalid_state;
    }
    http3_field_list fields;
    if (!fields.prepare_interim_response(response, impl_->outbound_field_limit())) {
        return http_submit_status::invalid_message;
    }
    const auto nv = fields.nv();
    const int result = nghttp3_conn_submit_info(impl_->connection_.get(), *native_id, nv.data(), nv.size());
    impl_->throw_if_no_memory(result);
    return impl_->submit_status_from(result);
}

http_finish_status http3_connection::finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers) {
    if (impl_->role_ != http_connection_role::server) {
        throw std::logic_error("HTTP/3 client stream has no response to finish");
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    const auto validated = impl_->finishable_stream(*native_id);
    if (!validated) {
        return validated.error();
    }
    if ((*validated)->tunnel_active()) {
        throw std::logic_error("HTTP/3 tunnel stream is not open for finishing response");
    }
    if (trailers.empty()) {
        return impl_->end_body_stream(**validated);
    }
    return impl_->submit_trailers(stream_id, trailers);
}

http_submit_status http3_connection::submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date) {
    const auto stream = impl_->response_submission_stream(stream_id);
    if (!stream) {
        return stream.error() == http_response_head_error::closed ? http_submit_status::closed : http_submit_status::invalid_state;
    }
    if (!(*stream)->is_connect_request()) {
        return http_submit_status::invalid_state;
    }
    const auto plan = detail::plan_http_binary_connect_response_head(response);
    if (!plan) {
        return http_submit_status::invalid_message;
    }
    if (const auto error = impl_->submit_final_response(**stream, response, {*plan, http_stream_end::keep_open}, generated_date)) {
        return *error == http_response_head_error::closed ? http_submit_status::closed : http_submit_status::invalid_message;
    }
    return http_submit_status::accepted;
}

websocket_handshake_validation_result http3_connection::validate_websocket_handshake(http_stream_id stream_id, const http_request& request, websocket_handshake_validation_options options) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (impl_->connection_error_ || !native_id) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (stream == nullptr || !stream->websocket_bootstrap_pending()) {
        return tl::unexpected(websocket_handshake_error::invalid_request);
    }
    return detail::validate_extended_connect_websocket_headers(request, options);
}

tl::expected<websocket_extended_connect_negotiation, http_response_head_error> http3_connection::submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options, std::optional<std::time_t> generated_date) {
    const auto stream = impl_->response_submission_stream(stream_id);
    if (!stream) {
        return tl::unexpected(stream.error());
    }
    if (!(*stream)->websocket_bootstrap_pending() || !validation.has_value()) {
        return tl::unexpected(http_response_head_error::invalid_state);
    }
    const detail::binary_websocket_response_preparation preparation(request, options);
    http3_field_list fields;
    if (!fields.prepare_websocket_response(preparation, impl_->outbound_field_limit(), generated_date)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    std::string owned_subprotocol(preparation.subprotocol());
    const auto status = impl_->submit_head(**stream, fields.nv(), {.ends_with_head_ = false});
    if (status != http_submit_status::accepted) {
        return tl::unexpected(impl::head_error_from(status));
    }
    return websocket_extended_connect_negotiation(std::move(owned_subprotocol), preparation.compression());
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
    return impl_->control_output_.queue(origins.span(), impl_->max_stream_output_bytes_);
}

http_submit_status http3_connection::submit_priority_update(http_stream_id stream_id, http_priority_fields fields) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (impl_->role_ != http_connection_role::client || !impl_->control_streams_bound() || !native_id || (*native_id & 3) != 0) {
        return http_submit_status::invalid_state;
    }
    std::array<char, 32> encoded{};
    const auto size = encode_http_priority(encoded, fields);
    if (!size) {
        return http_submit_status::invalid_message;
    }
    const int result = nghttp3_conn_set_client_stream_priority(impl_->connection_.get(), *native_id, reinterpret_cast<const std::uint8_t*>(encoded.data()), *size);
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
