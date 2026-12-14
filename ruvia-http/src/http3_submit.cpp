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

#include "http3_connection_impl.h"
#include "http_binary_fields.h"
#include "http_binary_message.h"
#include "http_field_validation.h"
#include "http_message_framing_fields.h"
#include "http_response_framing.h"
#include "http_uri_syntax.h"
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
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
#include "ruvia/websocket_handshake.h"
#include "websocket_negotiation.h"

namespace ruvia {
namespace {

using http3_field_list = detail::http_binary_field_section<nghttp3_nv, NGHTTP3_NV_FLAG_NEVER_INDEX, NGHTTP3_NV_FLAG_NO_COPY_NAME>;

}  // namespace

byte_view http3_connection::impl::body_output::view(const chunk& value) noexcept {
    if (const auto* owned = std::get_if<outbound_bytes>(&value)) {
        return owned->bytes();
    }
    if (const auto* run = std::get_if<inline_run>(&value)) {
        return {run->bytes_.data(), run->size_};
    }
    return std::get<std::vector<std::byte>>(value);
}

void http3_connection::impl::body_output::append_copy(byte_view bytes) {
    // Bound the prefix retained by a partial ACK. Never grow a chunk after
    // read_body_callback supplied its address, even before QUIC commits it.
    constexpr std::size_t max_run_bytes = 4096;
    if (bytes.size() < max_run_bytes && chunks_.has_unprovided()) {
        auto& tail = chunks_.back();
        if (auto* run = std::get_if<inline_run>(&tail); run && run->size_ <= max_run_bytes - bytes.size()) {
            const auto total = run->size_ + bytes.size();
            if (total <= run->bytes_.size()) {
                std::ranges::copy(bytes, run->bytes_.data() + run->size_);
                run->size_ = total;
            } else {
                // Publish only after both the old prefix and new bytes are safe.
                std::vector<std::byte> joined;
                joined.reserve((std::max)(total, inline_capacity * 4U));
                joined.insert(joined.end(), run->bytes_.data(), run->bytes_.data() + run->size_);
                joined.insert(joined.end(), bytes.begin(), bytes.end());
                tail.emplace<std::vector<std::byte>>(std::move(joined));
            }
            return;
        }
        if (auto* run = std::get_if<std::vector<std::byte>>(&tail); run && run->size() <= max_run_bytes - bytes.size()) {
            run->insert(run->end(), bytes.begin(), bytes.end());
            return;
        }
    }

    if (bytes.size() <= inline_capacity) {
        auto& run = std::get<inline_run>(chunks_.emplace_back(std::in_place_type<inline_run>));
        std::ranges::copy(bytes, run.bytes_.data());
        run.size_ = bytes.size();
    } else {
        chunks_.emplace_back(std::in_place_type<std::vector<std::byte>>, bytes.begin(), bytes.end());
    }
}

void http3_connection::impl::body_output::append(byte_view bytes, outbound_bytes* owner) {
    const auto count = bytes.size();
    if (owner != nullptr) {
        chunks_.emplace_back(std::in_place_type<outbound_bytes>, std::move(*owner));
    } else {
        append_copy(bytes);
    }
    pending_bytes_ += count;
}

void http3_connection::impl::body_output::discard_unprovided(outbound_bytes* restore) noexcept {
    while (chunks_.has_unprovided()) {
        auto& last = chunks_.back();
        pending_bytes_ -= view(last).size();
        // A failed resume has exactly one new chunk: the reader had stalled
        // for lack of data. Give an adopted payload back before unlinking it.
        if (restore != nullptr) {
            *restore = std::move(std::get<outbound_bytes>(last));
        }
        chunks_.pop_back();
    }
}

byte_view http3_connection::impl::body_output::provide() & noexcept {
    const auto bytes = view(chunks_.next_to_provide());
    chunks_.advance_provide_cursor();
    return bytes;
}

void http3_connection::impl::body_output::acknowledge(std::uint64_t bytes) {
    const auto released = bytes;
    while (bytes != 0) {
        if (!chunks_.has_provided()) {
            throw std::logic_error(chunks_.has_unprovided() ? "nghttp3 acknowledged unprovided body data" : "nghttp3 acknowledged excess body data");
        }
        const auto remaining = view(chunks_.front()).size() - ack_offset_;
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
    if (stream.write_aborted_) {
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
        stream.body_reader_blocked_ = true;
        return NGHTTP3_ERR_WOULDBLOCK;
    }
    return static_cast<nghttp3_ssize>(count);
}

http_submit_status http3_connection::impl::submit_head(std::int64_t stream_id, std::span<const nghttp3_nv> fields, http_connection_role sender, head_content content) {
    if (connection_error_) {
        return http_submit_status::closed;
    }
    if (role_ != sender) {
        return http_submit_status::invalid_state;
    }
    auto [stream_ptr, inserted] = streams_.try_emplace(stream_id);
    auto& stream = *stream_ptr;
    if (stream.head_submitted() || stream.write_aborted_) {
        return http_submit_status::invalid_state;
    }
    const auto previous_content = stream.local_content_;
    stream.send_phase_ = content.ends_with_head_ ? send_phase::head_ended : send_phase::body_open;
    if (content.ends_with_head_) {
        stream.local_content_.begin_forbidden();
    } else if (content.content_length_) {
        stream.local_content_.begin_known_length(*content.content_length_);
    } else {
        stream.local_content_.begin_unbounded();
    }
    const nghttp3_data_reader reader{.read_data = read_body_callback};
    const auto* data_reader = content.ends_with_head_ ? nullptr : &reader;
    const int result = sender == http_connection_role::client ? nghttp3_conn_submit_request(connection_.get(), stream_id, fields.data(), fields.size(), data_reader, &stream) : nghttp3_conn_submit_response(connection_.get(), stream_id, fields.data(), fields.size(), data_reader);
    if (result != 0) {
        if (inserted) {
            streams_.erase(stream_id);
        } else {
            stream.send_phase_ = send_phase::head_pending;
            stream.local_content_ = previous_content;
        }
    }
    throw_if_no_memory(result);
    return submit_status_from(result);
}

std::optional<http_response_head_error> http3_connection::impl::response_head_admission_error(std::int64_t stream_id, std::optional<http_status_code> final_status) noexcept {
    if (connection_error_) {
        return http_response_head_error::closed;
    }
    if (role_ != http_connection_role::server || !control_streams_bound_) {
        return http_response_head_error::invalid_state;
    }
    const auto* stream = find_stream(stream_id);
    if (stream == nullptr || stream->write_aborted_) {
        return http_response_head_error::closed;
    }
    if (!stream->received_head_ || stream->head_submitted() || (final_status.has_value() && final_status->is_successful() && stream->is_connect_request())) {
        return http_response_head_error::invalid_state;
    }
    return std::nullopt;
}

http_response_head_error http3_connection::impl::head_error_from(http_submit_status status) noexcept {
    return status == http_submit_status::invalid_state || status == http_submit_status::invalid_message ? http_response_head_error::invalid_message : http_response_head_error::closed;
}

std::uint64_t http3_connection::impl::outbound_field_limit() const noexcept {
    const auto peer_limit = peer_settings_ ? peer_settings_->max_field_section_size_ : (remembered_settings_ ? remembered_settings_->max_field_section_size_ : (std::numeric_limits<std::uint64_t>::max)());
    return (std::min)(max_field_section_size_, peer_limit);
}

std::optional<http_response_head_error> http3_connection::impl::submit_final_response(std::int64_t stream_id, const http_response& response, const detail::http_framed_response_head_plan& plan, head_content content, std::optional<std::time_t> generated_date) {
    http3_field_list fields;
    if (!fields.prepare_response(response, plan, outbound_field_limit(), generated_date)) {
        return http_response_head_error::invalid_message;
    }
    const auto status = submit_head(stream_id, fields.nv(), http_connection_role::server, content);
    if (status != http_submit_status::accepted) {
        return head_error_from(status);
    }
    if (!response.status().is_successful()) {
        if (auto* stream = find_stream(stream_id)) {
            stream->tunnel_active_ = false;
        }
    }
    if (const auto overrides = detail::parse_http_binary_response_priority(response.headers())) {
        nghttp3_pri priority{};
        if (nghttp3_conn_get_stream_priority2(connection_.get(), &priority, stream_id) == 0) {
            detail::apply_http_binary_response_priority(priority, *overrides);
            const int priority_result = nghttp3_conn_set_server_stream_priority(connection_.get(), stream_id, &priority);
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
    if (stream == nullptr || stream->write_aborted_) {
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

int http3_connection::impl::resume_body_stream(std::int64_t stream_id, stream_state& stream) noexcept {
    // Only NGHTTP3_ERR_WOULDBLOCK suspends the pull source. An active reader
    // will see further DATA and EOF on its next pull without a scheduler hit.
    if (stream.body_reader_blocked_) {
        const int result = nghttp3_conn_resume_stream(connection_.get(), stream_id);
        if (result != 0) {
            return result;
        }
        stream.body_reader_blocked_ = false;
    }
    if (stream.transport_write_blocked_) {
        // Both a resume and a trailer submission can schedule frames without
        // transport credit. Leave them queued until unblock_stream().
        nghttp3_conn_block_stream(connection_.get(), stream_id);
    }
    return 0;
}

http_finish_status http3_connection::impl::end_body_stream(std::int64_t stream_id, stream_state& stream) {
    stream.send_phase_ = send_phase::body_ended;
    const int result = resume_body_stream(stream_id, stream);
    if (result != 0) {
        stream.send_phase_ = send_phase::body_open;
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
    if ((role_ == http_connection_role::client && stream.is_connect_request()) || stream.tunnel_active_) {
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
    stream.send_phase_ = send_phase::trailers_ended;
    const int resume_result = resume_body_stream(*native_id, stream);
    throw_if_no_memory(resume_result);
    if (resume_result != 0) {
        return finish_status_from(resume_result);
    }
    return http_finish_status::accepted;
}

http_submit_status http3_connection::impl::submit_regular_request(std::int64_t stream_id, const http_request_head_view& request) {
    const detail::http_binary_request_content content(request.content_);
    const auto method = classify_http_method(request.method_);
    const std::optional<std::string_view> authority = request.authority_ ? std::optional<std::string_view>(*request.authority_) : std::nullopt;
    std::array<char, max_decimal_size> length_bytes;
    const auto length = content.content_length_field(request.method_, length_bytes);
    if (!detail::http_binary_is_valid_outbound_regular_request_head(request, method, authority, content.indication(), length, outbound_field_limit(), request_target_policy_)) {
        return http_submit_status::invalid_message;
    }
    http3_field_list fields;
    fields.prepare_regular_request(request, authority, length);
    const auto status = submit_head(stream_id, fields.nv(), http_connection_role::client, {.ends_with_head_ = content.ends_with_head(), .content_length_ = content.declared_length()});
    if (status == http_submit_status::accepted) {
        auto& stream = *find_stream(stream_id);
        stream.request_method_ = method;
        stream.request_continue_gate_.begin(request.expectation_);
    }
    return status;
}

http_submit_status http3_connection::impl::submit_connect_request(std::int64_t stream_id, std::string_view authority, std::span<const http_header_view> headers, http_request_field_source source) {
    if (!detail::http_binary_is_valid_outbound_connect_request(authority, headers, source, outbound_field_limit())) {
        return http_submit_status::invalid_message;
    }
    http3_field_list fields;
    fields.prepare_connect_request(authority, headers);
    const auto status = submit_head(stream_id, fields.nv(), http_connection_role::client, {.ends_with_head_ = false});
    if (status == http_submit_status::accepted) {
        auto& stream = *find_stream(stream_id);
        stream.request_method_ = http_known_method::connect;
        stream.local_content_.begin_forbidden();
    }
    return status;
}

http_submit_status http3_connection::impl::submit_extended_connect_request(std::int64_t stream_id, const http_request_head_view& request, std::string_view authority) {
    const auto settings = peer_settings_ ? peer_settings_ : remembered_settings_;
    if (!settings) {
        return http_submit_status::peer_settings_pending;
    }
    if (!settings->enable_connect_protocol_) {
        return http_submit_status::peer_capability_unavailable;
    }
    const auto protocol = detail::http_binary_validate_extended_connect_request(*request.protocol_, request.scheme_, authority, request.target_, request.headers_, request.field_source_, outbound_field_limit(), request_target_policy_);
    if (!protocol) {
        return http_submit_status::invalid_message;
    }
    http3_field_list fields;
    fields.prepare_extended_connect_request(request, authority, *protocol);
    const auto status = submit_head(stream_id, fields.nv(), http_connection_role::client, {.ends_with_head_ = false});
    if (status == http_submit_status::accepted) {
        auto& stream = *find_stream(stream_id);
        stream.request_method_ = http_known_method::connect;
        stream.local_content_.begin_forbidden();
    }
    return status;
}

http_submit_status http3_connection::submit_request_head(http_stream_id stream_id, const http_request_head_view& request) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (impl_->role_ != http_connection_role::client || !impl_->control_streams_bound_ || !native_id || (*native_id & 3) != 0) {
        return http_submit_status::invalid_state;
    }
    if (draining()) {
        return http_submit_status::closed;
    }
    const auto kind = request.kind();
    if (kind == http_request_head_kind::regular) {
        return impl_->submit_regular_request(*native_id, request);
    }
    // A CONNECT request carries no content of its own; its DATA is the tunnel.
    if (request.content_.without_content() == nullptr || request.expectation_ != http_client_request_expectation::none) {
        return http_submit_status::invalid_message;
    }
    const auto authority = request.authority_.has_value() ? request.authority_->view() : std::string_view{};
    if (kind == http_request_head_kind::connect) {
        return impl_->submit_connect_request(*native_id, authority, request.headers_, request.field_source_);
    }
    if (kind == http_request_head_kind::extended_connect) {
        return impl_->submit_extended_connect_request(*native_id, request, authority);
    }
    return http_submit_status::invalid_message;
}

http_submit_status http3_connection::submit_websocket_request_head(http_stream_id stream_id, const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers, http_request_field_source source) {
    const auto staged_headers = detail::stage_websocket_extended_connect_fields(negotiation, headers.view());
    return submit_request_head(stream_id,
        {
            .method_ = "CONNECT",
            .protocol_ = "websocket",
            .scheme_ = scheme,
            .authority_ = authority,
            .target_ = target,
            .headers_ = staged_headers.view(),
            .field_source_ = source,
        });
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
        return {.status_ = impl_->end_body_stream(*native_id, *stream) == http_finish_status::accepted ? http_data_submit_status::complete : http_data_submit_status::closed};
    }
    switch (stream->local_content_.check_accept(bytes.size(), ending)) {
        case detail::http_local_content_check::accepted:
            break;
        case detail::http_local_content_check::length_exceeded:
        case detail::http_local_content_check::length_incomplete:
            return {.status_ = http_data_submit_status::invalid_message};
        case detail::http_local_content_check::not_started:
        case detail::http_local_content_check::forbidden:
            throw std::logic_error("HTTP/3 stream content is not allowed");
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
    if (stream->body_reader_blocked_) {
        const int result = impl_->resume_body_stream(*native_id, *stream);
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
    const auto view = bytes.bytes();
    return submit_data_impl(stream_id, view, &bytes, end_stream);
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
    if (stream == nullptr || stream->write_aborted_) {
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
        if (stream->write_aborted_) {
            return true;
        }
        const bool fin_pending = stream->send_phase_ == impl::send_phase::head_ended || stream->body_finished();
        if (stream->body_.has_unprovided() || (fin_pending && !stream->progress_.fin_committed_)) {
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
    if (impl_->connection_error_ || stream == nullptr || !stream->body_open() || stream->local_content_.forbidden() != nullptr || !stream->request_continue_gate_.open()) {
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
    return impl_->end_body_stream(*native_id, **validated);
}

http_finish_status http3_connection::finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers) {
    if (impl_->role_ != http_connection_role::client) {
        throw std::logic_error("HTTP/3 server stream has no request to finish");
    }
    if (trailers.empty()) {
        return finish_stream(stream_id);
    }
    return impl_->submit_trailers(stream_id, trailers.span());
}

tl::expected<http_buffered_response_write_plan, http_response_head_error> http3_connection::submit_response_head(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return tl::unexpected(http_response_head_error::closed);
    }
    if (const auto error = impl_->response_head_admission_error(*native_id, response.status())) {
        return tl::unexpected(*error);
    }
    const auto head_plan_result = detail::plan_http_binary_buffered_response_head(impl_->find_stream(*native_id)->request_method_, write_plan, response);
    if (!head_plan_result) {
        return tl::unexpected(head_plan_result.error());
    }
    const bool send_body = write_plan.send_body();
    const impl::head_content content{.ends_with_head_ = !send_body, .content_length_ = send_body ? std::optional<std::uint64_t>(write_plan.content_length()) : std::nullopt};
    if (const auto error = impl_->submit_final_response(*native_id, response, *head_plan_result, content, generated_date)) {
        return tl::unexpected(*error);
    }
    return write_plan;
}

tl::expected<http_response_stream_commit_plan, http_response_head_error> http3_connection::submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent, std::optional<std::time_t> generated_date) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return tl::unexpected(http_response_head_error::closed);
    }
    if (const auto error = impl_->response_head_admission_error(*native_id, response.status())) {
        return tl::unexpected(*error);
    }
    const auto prepared = detail::prepare_http_binary_streaming_response_head(impl_->find_stream(*native_id)->request_method_, std::move(response), trailer_intent);
    if (!prepared) {
        return tl::unexpected(prepared.error());
    }
    const auto& commit_plan = prepared->head_.commit_plan();
    const bool ends_with_head = commit_plan.head_disposition() == http_response_stream_head_disposition::message_ended;
    const impl::head_content content{.ends_with_head_ = ends_with_head, .content_length_ = ends_with_head ? std::nullopt : prepared->fields_.streaming_content_length()};
    if (const auto error = impl_->submit_final_response(*native_id, prepared->head_.response(), prepared->fields_, content, generated_date)) {
        return tl::unexpected(*error);
    }
    return commit_plan;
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
    if (stream->write_aborted_) {
        return http_submit_status::closed;
    }
    if (!impl_->control_streams_bound_ || !stream->received_head_ || stream->head_submitted()) {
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
    if (trailers.empty()) {
        return finish_stream(stream_id);
    }
    return impl_->submit_trailers(stream_id, trailers);
}

http_submit_status http3_connection::submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::closed;
    }
    if (const auto error = impl_->response_head_admission_error(*native_id)) {
        return *error == http_response_head_error::closed ? http_submit_status::closed : http_submit_status::invalid_state;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (!stream->received_head_ || !stream->is_connect_request()) {
        return http_submit_status::invalid_state;
    }
    const auto plan = detail::plan_http_binary_connect_response_head(response);
    if (!plan) {
        return http_submit_status::invalid_message;
    }
    if (const auto error = impl_->submit_final_response(*native_id, response, *plan, {.ends_with_head_ = false}, generated_date)) {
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
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return tl::unexpected(http_response_head_error::closed);
    }
    if (const auto error = impl_->response_head_admission_error(*native_id)) {
        return tl::unexpected(*error);
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (!stream->websocket_bootstrap_pending() || !validation.has_value()) {
        return tl::unexpected(http_response_head_error::invalid_state);
    }
    const detail::binary_websocket_response_preparation preparation(request, options);
    http3_field_list fields;
    if (!fields.prepare_websocket_response(preparation, impl_->outbound_field_limit(), generated_date)) {
        return tl::unexpected(http_response_head_error::invalid_message);
    }
    std::string owned_subprotocol(preparation.subprotocol());
    const auto status = impl_->submit_head(*native_id, fields.nv(), http_connection_role::server, {.ends_with_head_ = false});
    if (status != http_submit_status::accepted) {
        return tl::unexpected(impl::head_error_from(status));
    }
    return websocket_extended_connect_negotiation(std::move(owned_subprotocol), preparation.compression());
}

std::optional<http3_datagram_prefix> http3_connection::datagram_prefix(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return std::nullopt;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (impl_->connection_error_ || !impl_->enable_h3_datagram_ || !impl_->peer_settings_ || !impl_->peer_settings_->h3_datagram_ || (*native_id & 3) != 0 || stream == nullptr || stream->write_aborted_) {
        return std::nullopt;
    }
    http3_datagram_prefix prefix;
    const auto encoded = encode_quic_varint(mutable_byte_view(prefix.bytes_), stream_id / 4);
    if (!encoded) {
        return std::nullopt;
    }
    prefix.size_ = *encoded;
    return prefix;
}

http_submit_status http3_connection::submit_origin_advertisement(argument_list<std::string_view> origins) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    if (impl_->role_ != http_connection_role::server || !impl_->control_streams_bound_ || drain_final()) {
        return http_submit_status::invalid_state;
    }
    return impl_->control_output_.queue(origins.span(), impl_->max_stream_output_bytes_);
}

http_submit_status http3_connection::submit_priority_update(http_stream_id stream_id, http_priority_fields fields) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (impl_->role_ != http_connection_role::client || !impl_->control_streams_bound_ || !native_id || (*native_id & 3) != 0) {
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
