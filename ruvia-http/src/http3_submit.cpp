#include <nghttp3/nghttp3.h>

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

#include "http3_connection_impl.h"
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

int http3_connection::impl::acked_stream_data_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t bytes, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        auto* stream_ptr = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream_ptr == nullptr) {
            return;
        }
        auto& stream = *stream_ptr;
        if (stream.write_aborted_) {
            return;
        }
        auto& chunks = stream.body_;
        while (bytes != 0 && !chunks.empty()) {
            auto& chunk = chunks.front();
            if (!chunk.provided_) {
                throw std::logic_error("nghttp3 acknowledged unprovided body data");
            }
            const auto remaining = chunk.bytes_.size() - chunk.acknowledged_;
            const auto consumed = static_cast<std::size_t>((std::min)(bytes, static_cast<std::uint64_t>(remaining)));
            chunk.acknowledged_ += consumed;
            stream.pending_bytes_ -= consumed;
            bytes -= consumed;
            if (chunk.acknowledged_ == chunk.bytes_.size()) {
                chunks.pop_front();
            }
        }
        if (bytes != 0) {
            throw std::logic_error("nghttp3 acknowledged excess body data");
        }
    });
}

nghttp3_ssize http3_connection::impl::read_body_callback(nghttp3_conn*, std::int64_t, nghttp3_vec* vectors, std::size_t vector_count, std::uint32_t* flags, void*, void* stream_user_data) noexcept {
    auto& stream = *static_cast<stream_state*>(stream_user_data);
    std::size_t count = 0;
    bool all_provided = true;
    for (auto& chunk : stream.body_) {
        if (chunk.provided_) {
            continue;
        }
        if (count == vector_count) {
            all_provided = false;
            break;
        }
        vectors[count++] = {
            const_cast<std::uint8_t*>(reinterpret_cast<const std::uint8_t*>(chunk.bytes_.bytes().data())),
            chunk.bytes_.size(),
        };
        chunk.provided_ = true;
    }
    if (stream.body_finished() && all_provided) {
        *flags |= NGHTTP3_DATA_FLAG_EOF;
        if (stream.send_phase_ == send_phase::trailers_ended) {
            *flags |= NGHTTP3_DATA_FLAG_NO_END_STREAM;
        }
    }
    if (count == 0 && !stream.body_finished()) {
        return NGHTTP3_ERR_WOULDBLOCK;
    }
    return static_cast<nghttp3_ssize>(count);
}

http_submit_status http3_connection::impl::submit_head(std::int64_t stream_id, const nghttp3_nv* fields, std::size_t field_count, bool end_stream, bool request, std::optional<std::uint64_t> content_length) {
    if (connection_error_) {
        return http_submit_status::closed;
    }
    if ((request && role_ != http_connection_role::client) || (!request && role_ != http_connection_role::server)) {
        return http_submit_status::invalid_state;
    }
    // Response heads contain exactly one pseudo-field (:status). Match the
    // inbound limit on regular fields after adding generated metadata.
    if (!request && field_count > max_http_header_fields + 1) {
        return http_submit_status::invalid_message;
    }
    auto position = streams_.find(stream_id);
    bool inserted = false;
    if (position == streams_.end()) {
        auto result = streams_.try_emplace(stream_id);
        position = result.first;
        inserted = result.second;
    }
    auto& stream = position->second;
    if (stream.head_submitted() || stream.write_aborted_) {
        return http_submit_status::invalid_state;
    }
    const auto previous_content = stream.local_content_;
    stream.send_phase_ = end_stream ? send_phase::head_ended : send_phase::body_open;
    if (end_stream) {
        stream.local_content_.begin_forbidden();
    } else if (content_length) {
        stream.local_content_.begin_known_length(*content_length);
    } else {
        stream.local_content_.begin_unbounded();
    }
    const nghttp3_data_reader reader{.read_data = read_body_callback};
    const int result = request ? nghttp3_conn_submit_request(connection_, stream_id, fields, field_count, end_stream ? nullptr : &reader, &stream) : nghttp3_conn_submit_response(connection_, stream_id, fields, field_count, end_stream ? nullptr : &reader);
    if (result != 0) {
        if (inserted) {
            streams_.erase(position);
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
    if (role_ != http_connection_role::server) {
        return http_response_head_error::invalid_state;
    }
    const auto* stream = find_stream(stream_id);
    if (stream == nullptr || stream->write_aborted_) {
        return http_response_head_error::closed;
    }
    if (!stream->received_head_ || stream->head_submitted() || (final_status.has_value() && final_status->is_successful() && stream->connect_)) {
        return http_response_head_error::invalid_state;
    }
    return std::nullopt;
}

http_response_head_error http3_connection::impl::head_error_from(http_submit_status status) noexcept {
    return status == http_submit_status::invalid_state || status == http_submit_status::invalid_message ? http_response_head_error::invalid_message : http_response_head_error::closed;
}

std::uint64_t http3_connection::impl::outbound_field_limit() const noexcept {
    const auto peer_limit = peer_settings_ ? peer_settings_->max_field_section_size_ : (remembered_settings_ ? remembered_settings_->max_field_section_size_ : std::numeric_limits<std::uint64_t>::max());
    return (std::min)(max_field_section_size_, peer_limit);
}

std::optional<http_response_head_error> http3_connection::impl::submit_final_response(std::int64_t stream_id, const http_response& response, const detail::http_framed_response_head_plan& plan, bool end_stream, std::optional<std::uint64_t> content_length) {
    field_release_guard guard{fields_};
    if (!detail::append_http_binary_response_fields(fields_, response, plan, outbound_field_limit())) {
        return http_response_head_error::invalid_message;
    }
    const auto nv = fields_.nv();
    const auto status = submit_head(stream_id, nv.data(), nv.size(), end_stream, false, content_length);
    if (status != http_submit_status::accepted) {
        return head_error_from(status);
    }
    const auto parsed = parse_http_priority(response.headers());
    if (const auto* fields = std::get_if<http_priority_fields>(&parsed); fields != nullptr && (fields->urgency_ || fields->incremental_)) {
        nghttp3_pri priority{};
        if (nghttp3_conn_get_stream_priority2(connection_, &priority, stream_id) == 0) {
            if (fields->urgency_) {
                priority.urgency = fields->urgency_->value();
            }
            if (fields->incremental_) {
                priority.inc = *fields->incremental_ ? 1 : 0;
            }
            (void)nghttp3_conn_set_server_stream_priority(connection_, stream_id, &priority);
        }
    }
    return std::nullopt;
}

http3_connection::impl::stream_state* http3_connection::impl::open_content_stream(std::int64_t stream_id) {
    if (connection_error_) {
        return nullptr;
    }
    auto* stream = find_stream(stream_id);
    if (stream == nullptr || stream->write_aborted_) {
        return nullptr;
    }
    if (!stream->body_open()) {
        throw std::logic_error("HTTP/3 stream content is not open");
    }
    return stream;
}

std::variant<http3_connection::impl::stream_state*, http_finish_status> http3_connection::impl::finishable_stream(std::int64_t stream_id) {
    auto* stream = open_content_stream(stream_id);
    if (stream == nullptr) {
        return http_finish_status::closed;
    }
    if (role_ == http_connection_role::client && !stream->connect_) {
        if (stream->continue_pending_) {
            throw std::logic_error("HTTP/3 stream is awaiting 100-continue");
        }
        if (stream->request_content_canceled_) {
            throw std::logic_error("HTTP/3 request content was canceled");
        }
    }
    if (!stream->local_content_.length_complete()) {
        return http_finish_status::invalid_message;
    }
    return stream;
}

http_finish_status http3_connection::impl::finish_status_from(int result) noexcept {
    return transport_status_from(result) == http3_transport_status::accepted ? http_finish_status::accepted : http_finish_status::closed;
}

int http3_connection::impl::resume_body_stream(std::int64_t stream_id, const stream_state& stream) noexcept {
    const int result = nghttp3_conn_resume_stream(connection_, stream_id);
    if (result == 0 && stream.transport_write_blocked_) {
        // nghttp3 can schedule queued frames when the body reader resumes,
        // even without transport credit. Leave the queue intact for unblock.
        nghttp3_conn_block_stream(connection_, stream_id);
    }
    return result;
}

http_finish_status http3_connection::impl::submit_trailer_nv(std::int64_t stream_id, stream_state& stream, const nghttp3_nv* nv, std::size_t count) {
    const int result = nghttp3_conn_submit_trailers(connection_, stream_id, nv, count);
    if (result != 0) {
        throw_if_no_memory(result);
        return finish_status_from(result);
    }
    stream.send_phase_ = send_phase::trailers_ended;
    const int resume_result = resume_body_stream(stream_id, stream);
    if (resume_result != 0) {
        throw_if_no_memory(resume_result);
        return finish_status_from(resume_result);
    }
    return http_finish_status::accepted;
}

http_submit_status http3_connection::impl::submit_regular_request(std::int64_t stream_id, const http_request_head_view& request) {
    const auto& content = request.content_;
    const auto declared_length = content.declared_length();
    const auto* known_length = content.known_length_content();
    // The head ends the stream only when no content can follow it.
    const bool end_stream = content.without_content() != nullptr || (known_length != nullptr && known_length->length().value() == 0);
    const auto content_indication = content.without_content() == nullptr && (!declared_length || declared_length->value() != 0) ? http_request_content_indication::will_follow : http_request_content_indication::no_content;
    const auto method = classify_http_method(request.method_);
    const std::optional<std::string_view> authority = request.authority_ ? std::optional<std::string_view>(*request.authority_) : std::nullopt;
    std::array<char, max_decimal_size> length_bytes;
    const auto length = declared_length && request.method_ != "TRACE" ? format_decimal(length_bytes, declared_length->value()) : std::string_view{};
    const auto headers = static_cast<std::span<const http_header_view>>(request.headers_);
    if (!detail::http_binary_is_valid_outbound_regular_request_head(request.method_, method, request.scheme_, detail::http_uri_scheme_default_port(request.scheme_), authority, request.target_, headers, content_indication, length, request.expectation_, request.field_source_, outbound_field_limit(), request_target_policy_)) {
        return http_submit_status::invalid_message;
    }
    field_release_guard guard{fields_};
    fields_.clear();
    fields_.reserve(headers.size() + 6);
    fields_.add(":method", request.method_);
    fields_.add(":scheme", request.scheme_);
    if (authority) {
        fields_.add(":authority", *authority);
    }
    fields_.add(":path", request.target_);
    fields_.add_lowercase_fields(headers);
    if (request.expectation_ == http_client_request_expectation::continue_) {
        fields_.add("expect", detail::http_continue_expectation_token);
    }
    if (!length.empty()) {
        fields_.add("content-length", length);
    }
    const auto nv = fields_.nv();
    const auto status = submit_head(stream_id, nv.data(), nv.size(), end_stream, true, declared_length ? std::optional<std::uint64_t>(declared_length->value()) : std::nullopt);
    if (status == http_submit_status::accepted) {
        auto& stream = *find_stream(stream_id);
        stream.request_method_ = method;
        stream.continue_pending_ = request.expectation_ == http_client_request_expectation::continue_;
    }
    return status;
}

http_submit_status http3_connection::impl::submit_connect_request(std::int64_t stream_id, std::string_view authority, std::span<const http_header_view> headers, http_request_field_source source) {
    detail::request_target_view target;
    detail::binary_field_section_size budget(outbound_field_limit());
    detail::request_field_state fields(detail::request_field_framing::binary);
    if (!detail::parse_request_target(http_known_method::connect, authority, target) || !budget.add(":method", "CONNECT") || !budget.add(":authority", authority) || !detail::http_binary_are_valid_outbound_request_headers(authority, 0, headers, false, false, budget, fields, source)) {
        return http_submit_status::invalid_message;
    }
    field_release_guard guard{fields_};
    fields_.clear();
    fields_.reserve(headers.size() + 2);
    fields_.add(":method", "CONNECT");
    fields_.add(":authority", authority);
    fields_.add_lowercase_fields(headers);
    const auto nv = fields_.nv();
    const auto status = submit_head(stream_id, nv.data(), nv.size(), false, true);
    if (status == http_submit_status::accepted) {
        auto& stream = *find_stream(stream_id);
        stream.request_method_ = http_known_method::connect;
        stream.connect_ = true;
        stream.local_content_.begin_forbidden();
    }
    return status;
}

http_submit_status http3_connection::impl::submit_extended_connect_request(std::int64_t stream_id, std::string_view requested_protocol, std::string_view scheme, std::string_view authority, std::string_view target, std::span<const http_header_view> headers, http_request_field_source source) {
    const auto settings = peer_settings_ ? peer_settings_ : remembered_settings_;
    if (!settings) {
        return http_submit_status::peer_settings_pending;
    }
    if (!settings->enable_connect_protocol_) {
        return http_submit_status::peer_capability_unavailable;
    }
    const auto protocol = detail::http_binary_validate_extended_connect_request(requested_protocol, scheme, authority, target, headers, source, outbound_field_limit(), request_target_policy_);
    if (!protocol) {
        return http_submit_status::invalid_message;
    }
    field_release_guard guard{fields_};
    fields_.clear();
    fields_.reserve(headers.size() + 5);
    fields_.add(":method", "CONNECT");
    fields_.add(":protocol", *protocol);
    fields_.add(":scheme", scheme);
    fields_.add(":authority", authority);
    fields_.add(":path", target);
    fields_.add_lowercase_fields(headers);
    const auto nv = fields_.nv();
    const auto status = submit_head(stream_id, nv.data(), nv.size(), false, true);
    if (status == http_submit_status::accepted) {
        auto& stream = *find_stream(stream_id);
        stream.request_method_ = http_known_method::connect;
        stream.connect_ = true;
        stream.websocket_ = *protocol == "websocket";
        stream.local_content_.begin_forbidden();
    }
    return status;
}

http_submit_status http3_connection::submit_request_head(http_stream_id stream_id, const http_request_head_view& request) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (impl_->role_ != http_connection_role::client || !native_id || (*native_id & 3) != 0) {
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
    const auto headers = static_cast<std::span<const http_header_view>>(request.headers_);
    const auto authority = request.authority_.has_value() ? request.authority_->view() : std::string_view{};
    if (kind == http_request_head_kind::connect) {
        return impl_->submit_connect_request(*native_id, authority, headers, request.field_source_);
    }
    if (kind == http_request_head_kind::extended_connect) {
        return impl_->submit_extended_connect_request(*native_id, *request.protocol_, request.scheme_, authority, request.target_, headers, request.field_source_);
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

http_data_submit_result http3_connection::submit_data_impl(http_stream_id stream_id, byte_view bytes, outbound_bytes* owned_bytes) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return {.status_ = http_data_submit_status::closed};
    }
    auto* stream = impl_->open_content_stream(*native_id);
    if (stream == nullptr) {
        return {.status_ = http_data_submit_status::closed};
    }
    if (impl_->role_ == http_connection_role::client && !stream->connect_) {
        if (stream->continue_pending_) {
            return {.status_ = http_data_submit_status::expectation_pending};
        }
        if (stream->request_content_canceled_) {
            throw std::logic_error("HTTP/3 request content was canceled");
        }
    }
    if (bytes.empty()) {
        return {};
    }
    switch (stream->local_content_.check_accept(bytes.size(), false)) {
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
    const auto budget = impl_->connection_error_ || !stream->body_open() || stream->local_content_.forbidden() != nullptr ? std::size_t{0} : limit - (std::min)(limit, stream->pending_bytes_);
    const auto accepted = (std::min)(bytes.size(), budget);
    if (accepted == 0) {
        return {.status_ = http_data_submit_status::backpressured};
    }
    const bool moved = owned_bytes != nullptr && accepted == bytes.size();
    if (moved) {
        stream->body_.emplace_back(std::move(*owned_bytes));
    } else {
        stream->body_.emplace_back(bytes.subspan(0, accepted));
    }
    stream->pending_bytes_ += accepted;
    const int result = impl_->resume_body_stream(*native_id, *stream);
    if (result != 0) {
        if (moved) {
            *owned_bytes = std::move(stream->body_.back().bytes_);
        }
        stream->body_.pop_back();
        stream->pending_bytes_ -= accepted;
        impl_->throw_if_no_memory(result);
        (void)impl_->transport_status_from(result);
        return {.status_ = http_data_submit_status::closed};
    }
    stream->local_content_.commit(accepted);
    return {.consumed_bytes_ = accepted, .status_ = accepted == bytes.size() ? http_data_submit_status::complete : http_data_submit_status::backpressured};
}

http_data_submit_result http3_connection::submit_data(http_stream_id stream_id, std::string_view bytes) {
    return submit_data_impl(stream_id, as_bytes(bytes), nullptr);
}

http_data_submit_result http3_connection::submit_data_owned(http_stream_id stream_id, outbound_bytes&& bytes) {
    const auto view = bytes.bytes();
    return submit_data_impl(stream_id, view, &bytes);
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
    if (impl_->role_ != http_connection_role::client || !stream->continue_pending_) {
        return http_request_content_release_status::not_pending;
    }
    stream->continue_pending_ = false;
    return http_request_content_release_status::released;
}

std::size_t http3_connection::unacknowledged_data_bytes(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return 0;
    }
    const auto position = impl_->streams_.find(*native_id);
    return position == impl_->streams_.end() ? 0 : position->second.pending_bytes_;
}

bool http3_connection::output_flushed(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    return !native_id || nghttp3_conn_is_stream_flushed(impl_->connection_, *native_id) != 0;
}

std::size_t http3_connection::available_output_bytes(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return 0;
    }
    const auto position = impl_->streams_.find(*native_id);
    if (impl_->connection_error_ || position == impl_->streams_.end() || !position->second.body_open() || position->second.local_content_.forbidden() != nullptr) {
        return 0;
    }
    const auto limit = impl_->max_stream_output_bytes_;
    return limit - (std::min)(limit, position->second.pending_bytes_);
}

http_finish_status http3_connection::finish_stream(http_stream_id stream_id) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    const auto validated = impl_->finishable_stream(*native_id);
    if (const auto* status = std::get_if<http_finish_status>(&validated)) {
        return *status;
    }
    auto* stream = std::get<impl::stream_state*>(validated);
    stream->send_phase_ = impl::send_phase::body_ended;
    const int result = impl_->resume_body_stream(*native_id, *stream);
    if (result != 0) {
        stream->send_phase_ = impl::send_phase::body_open;
        impl_->throw_if_no_memory(result);
        return impl_->finish_status_from(result);
    }
    return http_finish_status::accepted;
}

http_finish_status http3_connection::finish_request(http_stream_id stream_id, std::span<const http_header_view> trailers) {
    if (impl_->role_ != http_connection_role::client) {
        throw std::logic_error("HTTP/3 server stream has no request to finish");
    }
    if (trailers.empty()) {
        return finish_stream(stream_id);
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    const auto validated = impl_->finishable_stream(*native_id);
    if (const auto* status = std::get_if<http_finish_status>(&validated)) {
        return *status;
    }
    auto* stream = std::get<impl::stream_state*>(validated);
    detail::binary_field_section_size budget(impl_->outbound_field_limit());
    for (const auto& field : trailers) {
        if (!detail::http_binary_is_valid_outbound_regular_header(field.name(), field.value()) || detail::is_forbidden_http_request_trailer_name(field.name()) || !budget.add(field.name(), field.value())) {
            return http_finish_status::invalid_message;
        }
    }
    impl::field_release_guard guard{impl_->fields_};
    impl_->fields_.clear();
    impl_->fields_.reserve(trailers.size());
    impl_->fields_.add_lowercase_fields(trailers);
    const auto nv = impl_->fields_.nv();
    return impl_->submit_trailer_nv(*native_id, *stream, nv.data(), nv.size());
}

std::variant<http_buffered_response_write_plan, http_response_head_error> http3_connection::submit_response_head(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_response_head_error::closed;
    }
    if (const auto error = impl_->response_head_admission_error(*native_id, response.status())) {
        return *error;
    }
    if (write_plan.body_plan().request_method() != impl_->find_stream(*native_id)->request_method_ || !write_plan.matches_response(response)) {
        return http_response_head_error::response_plan_mismatch;
    }
    if (detail::http_binary_final_response_control_plan(response).has_value()) {
        return http_response_head_error::invalid_message;
    }
    const auto head_plan_result = detail::http_framed_buffered_response_head_plan(write_plan, response);
    const auto* head_plan = std::get_if<detail::http_framed_response_head_plan>(&head_plan_result);
    if (head_plan == nullptr) {
        const auto error = std::get<detail::http_framed_response_head_plan_error>(head_plan_result);
        return error == detail::http_framed_response_head_plan_error::response_status_mismatch || error == detail::http_framed_response_head_plan_error::response_representation_mismatch ? http_response_head_error::response_plan_mismatch : http_response_head_error::invalid_message;
    }
    const bool send_body = write_plan.send_body();
    if (const auto error = impl_->submit_final_response(*native_id, response, *head_plan, !send_body, send_body ? std::optional<std::uint64_t>(write_plan.content_length()) : std::nullopt)) {
        return *error;
    }
    return write_plan;
}

std::variant<http_response_stream_commit_plan, http_response_head_error> http3_connection::submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_response_head_error::closed;
    }
    if (const auto error = impl_->response_head_admission_error(*native_id, response.status())) {
        return *error;
    }
    auto commit_plan = plan_http_response_stream_commit(http_multiplexed_frames{}, impl_->find_stream(*native_id)->request_method_, response.status(), trailer_intent);
    if (!commit_plan.trailer_intent_allowed() || detail::http_binary_final_response_control_plan(response).has_value()) {
        return http_response_head_error::invalid_message;
    }
    auto prepared_head = prepare_http_response_stream_head(std::move(response), commit_plan);
    auto* stream_head = std::get_if<http_response_stream_head>(&prepared_head);
    if (stream_head == nullptr) {
        return std::get<http_response_head_error>(prepared_head);
    }
    const auto head_plan_result = detail::http_framed_streaming_response_head_plan(commit_plan.body_plan(), stream_head->response());
    const auto* head_plan = std::get_if<detail::http_framed_response_head_plan>(&head_plan_result);
    if (head_plan == nullptr) {
        return http_response_head_error::invalid_message;
    }
    const bool end_stream = commit_plan.head_disposition() == http_response_stream_head_disposition::message_ended;
    if (const auto error = impl_->submit_final_response(*native_id, stream_head->response(), *head_plan, end_stream, end_stream ? std::nullopt : head_plan->streaming_content_length())) {
        return *error;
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
    if (!stream->received_head_ || stream->head_submitted()) {
        return http_submit_status::invalid_state;
    }
    impl::field_release_guard guard{impl_->fields_};
    if (response.headers().size() > max_http_header_fields || !detail::append_http_binary_interim_response_fields(impl_->fields_, response, impl_->outbound_field_limit())) {
        return http_submit_status::invalid_message;
    }
    const auto nv = impl_->fields_.nv();
    const int result = nghttp3_conn_submit_info(impl_->connection_, *native_id, nv.data(), nv.size());
    impl_->throw_if_no_memory(result);
    return impl_->submit_status_from(result);
}

http_finish_status http3_connection::finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers) {
    if (trailers.empty()) {
        return finish_stream(stream_id);
    }
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_finish_status::closed;
    }
    const auto validated = impl_->finishable_stream(*native_id);
    if (const auto* status = std::get_if<http_finish_status>(&validated)) {
        return *status;
    }
    auto* stream = std::get<impl::stream_state*>(validated);
    const auto fields = trailers.fields();
    detail::binary_field_section_size budget(impl_->outbound_field_limit());
    for (const auto& field : fields) {
        if (!budget.add(field.name(), field.value())) {
            return http_finish_status::invalid_message;
        }
    }
    impl::field_release_guard guard{impl_->fields_};
    impl_->fields_.clear();
    impl_->fields_.reserve(fields.size());
    impl_->fields_.add_lowercase_fields(fields);
    const auto nv = impl_->fields_.nv();
    return impl_->submit_trailer_nv(*native_id, *stream, nv.data(), nv.size());
}

http_submit_status http3_connection::submit_connect_response_head(http_stream_id stream_id, const http_response& response) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_submit_status::closed;
    }
    if (const auto error = impl_->response_head_admission_error(*native_id)) {
        return *error == http_response_head_error::closed ? http_submit_status::closed : http_submit_status::invalid_state;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (!stream->received_head_ || !stream->connect_) {
        return http_submit_status::invalid_state;
    }
    if (!detail::is_valid_http_binary_connect_response_head(response) || detail::http_binary_final_response_control_plan(response).has_value()) {
        return http_submit_status::invalid_message;
    }
    const auto plan = detail::http_framed_connect_response_head_plan(plan_http_response_body(http_known_method::connect, response.status()));
    const auto* head = std::get_if<detail::http_framed_response_head_plan>(&plan);
    if (head == nullptr) {
        return http_submit_status::invalid_message;
    }
    if (const auto error = impl_->submit_final_response(*native_id, response, *head, false, std::nullopt)) {
        return *error == http_response_head_error::closed ? http_submit_status::closed : http_submit_status::invalid_message;
    }
    return http_submit_status::accepted;
}

websocket_handshake_validation_result http3_connection::validate_websocket_handshake(http_stream_id stream_id, const http_request& request, websocket_handshake_validation_options options) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return websocket_handshake_error::invalid_request;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (stream == nullptr || !stream->websocket_bootstrap_) {
        return websocket_handshake_error::invalid_request;
    }
    return detail::validate_extended_connect_websocket_headers(request, options);
}

std::variant<websocket_extended_connect_negotiation, http_response_head_error> http3_connection::submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options) {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (!native_id) {
        return http_response_head_error::closed;
    }
    if (const auto error = impl_->response_head_admission_error(*native_id)) {
        return *error;
    }
    const auto* stream = impl_->find_stream(*native_id);
    if (!stream->received_head_ || !stream->connect_ || !stream->websocket_ || !std::holds_alternative<std::monostate>(validation)) {
        return http_response_head_error::invalid_state;
    }
    const auto subprotocol = detail::choose_websocket_subprotocol(request, options.supported_subprotocols_);
    const auto compression = detail::websocket_negotiate_permessage_deflate(request, options.deflate_);
    const detail::websocket_compression_extension extensions(compression);
    detail::validate_websocket_response_headers(options.response_headers_, subprotocol, extensions.view());
    impl::field_release_guard guard{impl_->fields_};
    if (!detail::append_http_binary_websocket_response_fields(impl_->fields_, subprotocol, extensions.view(), options.response_headers_, impl_->outbound_field_limit())) {
        return http_response_head_error::invalid_message;
    }
    const auto nv = impl_->fields_.nv();
    const auto status = impl_->submit_head(*native_id, nv.data(), nv.size(), false, false);
    if (status != http_submit_status::accepted) {
        return impl::head_error_from(status);
    }
    return websocket_extended_connect_negotiation(std::string(subprotocol), compression);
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
    if (encoded.index() != 0) {
        return std::nullopt;
    }
    prefix.size_ = std::get<0>(encoded);
    return prefix;
}

http_submit_status http3_connection::submit_origin_advertisement(std::span<const std::string_view> origins) {
    if (impl_->connection_error_) {
        return http_submit_status::closed;
    }
    if (impl_->role_ != http_connection_role::server || !impl_->control_streams_bound_ || impl_->control_output_.shutdown_requested() || drain_final()) {
        return http_submit_status::invalid_state;
    }
    return impl_->control_output_.queue(origins, impl_->max_stream_output_bytes_);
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
    if (size.index() != 0) {
        return http_submit_status::invalid_message;
    }
    const int result = nghttp3_conn_set_client_stream_priority(impl_->connection_, *native_id, reinterpret_cast<const std::uint8_t*>(encoded.data()), std::get<0>(size));
    impl_->throw_if_no_memory(result);
    return impl_->submit_status_from(result);
}

std::optional<http_priority> http3_connection::stream_priority(http_stream_id stream_id) const noexcept {
    const auto native_id = detail::try_http3_stream_id(stream_id);
    if (impl_->connection_error_ || impl_->role_ != http_connection_role::server || !native_id || (*native_id & 3) != 0) {
        return std::nullopt;
    }
    nghttp3_pri pri{};
    if (nghttp3_conn_get_stream_priority2(impl_->connection_, &pri, *native_id) != 0) {
        return std::nullopt;
    }
    const auto urgency = http_priority_urgency::try_from_value(pri.urgency);
    if (!urgency) {
        return std::nullopt;
    }
    return http_priority{*urgency, pri.inc != 0};
}

}  // namespace ruvia
