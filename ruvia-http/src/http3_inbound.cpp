#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nghttp3/nghttp3.h>

#include "http3_connection_impl.h"
#include "http_advertisement_payload.h"
#include "http_binary_message.h"
#include "http_field_text.h"
#include "http_field_validation.h"
#include "http_message_access.h"
#include "http_message_framing_fields.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header.h"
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

void http3_connection::impl::observe_field(std::int64_t stream_id, const stream_state& stream, http3_field_observation_phase phase, std::size_t index, std::string_view name, std::string_view value) const noexcept {
    if (field_observer_ != nullptr) {
        field_observer_(observer_context_,
            http3_field_metadata{
                .stream_id_ = static_cast<http_stream_id>(stream_id),
                .section_ = stream.building_trailers_ ? http3_field_section_kind::trailer : http3_field_section_kind::header,
                .field_index_ = index,
                .phase_ = phase,
                .name_ = name,
                .value_ = value,
            });
    }
}

void http3_connection::impl::observe_frames(std::int64_t stream_id, std::span<const std::byte> bytes) {
    if (frame_observer_ == nullptr || bytes.empty()) {
        return;
    }
    auto position = std::ranges::find_if(frame_scanners_, [stream_id](const auto& entry_value) noexcept {
        return entry_value.stream_id_ == stream_id;
    });
    if (position == frame_scanners_.end()) {
        frame_scanners_.push_back({stream_id, detail::http3_received_frame_scanner((stream_id & 0x2) == 0)});
        position = std::prev(frame_scanners_.end());
    }
    position->scanner_.scan(bytes, [&](std::uint64_t type, std::uint64_t length) noexcept {
        frame_observer_(observer_context_,
            http3_frame_metadata{
                .observation_sequence_ = frame_observation_sequence_++,
                .stream_id_ = static_cast<http_stream_id>(stream_id),
                .type_ = static_cast<http3_frame_type>(type),
                .payload_length_ = length,
            });
    });
}

void http3_connection::impl::reject_received_message(std::int64_t stream_id, stream_state& stream) {
    if (stream.read_aborted_) {
        return;
    }
    abandon_header_block(stream);
    stream.read_aborted_ = true;
    stream.write_aborted_ = true;
    stream.body_.clear();
    stream.pending_bytes_ = 0;
    if (!stream.abort_source_) {
        stream.abort_source_ = http_stream_close_source::local;
    }
    publish_action(stream_id, http3_transport_action::stop_sending, http3_error_code::message_error, http3_transport_action_origin::local);
    publish_action(stream_id, http3_transport_action::reset_stream, http3_error_code::message_error, http3_transport_action_origin::local);
}

void http3_connection::impl::report_unprocessed(std::int64_t stream_id, stream_state& stream, bool read_open, bool write_open) {
    stream.unprocessed_ = true;
    stream.read_aborted_ = true;
    abandon_header_block(stream);
    publish(detail::http_stream_event_access::make<http_stream_request_unprocessed_event>(static_cast<http_stream_id>(stream_id)));
    if (read_open) {
        publish_action(stream_id, http3_transport_action::stop_sending, http3_error_code::request_cancelled, http3_transport_action_origin::local);
    }
    if (write_open) {
        stream.write_aborted_ = true;
        stream.body_.clear();
        stream.pending_bytes_ = 0;
        publish_action(stream_id, http3_transport_action::reset_stream, http3_error_code::request_cancelled, http3_transport_action_origin::local);
    }
}

bool http3_connection::impl::validate_received_response_trailers(stream_state& stream, std::vector<http_header>& fields) {
    if (!stream.received_head_ || !stream.remote_content_.length_complete()) {
        return false;
    }
    auto budget = http_trailer_section_budget();
    for (const auto& field : fields) {
        if (!detail::is_valid_binary_field_name(field.name()) || !is_valid_http_header_value(field.value()) || detail::is_forbidden_http_binary_response_field(field.name()) || !budget.add_field(field.name(), field.value())) {
            return false;
        }
    }
    std::erase_if(fields, [](const http_header& field) {
        return is_forbidden_http_response_trailer_field_name(field.name());
    });
    return true;
}

bool http3_connection::impl::validate_received_request_trailers(stream_state& stream, const std::vector<http_header>& fields) noexcept {
    if (!stream.received_head_ || stream.connect_ || fields.size() > max_http_header_fields) {
        return false;
    }
    for (const auto& field : fields) {
        if (!detail::is_valid_binary_field_name(field.name()) || !is_valid_http_header_value(field.value()) || detail::is_forbidden_http_binary_connection_field(field.name())) {
            return false;
        }
    }
    return true;
}

bool http3_connection::impl::publish_received_response_head(std::int64_t stream_id, stream_state& stream, std::vector<http_header>& fields, std::optional<http_received_status> status, bool status_invalid, bool stream_ended) {
    if (stream.received_head_ || status_invalid || !status || status->status() == http_status::switching_protocols || (status->status().is_informational() && stream_ended) || fields.size() > max_http_header_fields) {
        return false;
    }
    const auto plan = plan_http_response_body(stream.request_method_, status->status());
    detail::http_content_length_state length;
    bool has_length = false;
    for (const auto& field : fields) {
        if (!detail::is_valid_binary_field_name(field.name()) || !is_valid_http_header_value(field.value()) || detail::is_forbidden_http_binary_response_field(field.name())) {
            return false;
        }
        if (field.name() == "content-length" && !status->status().is_informational() && plan.content_semantics() != http_response_content_semantics::connect_tunnel) {
            if (length.parse_field(field.value()) != detail::http_content_length_parse_status::ok) {
                return false;
            }
            has_length = true;
        }
    }
    auto head = detail::http_client_response_head_access::make(*status, http_protocol_version::http3);
    if (!fields.empty()) {
        detail::http_client_response_head_access::headers(head) = std::move(fields);
    }
    if (status->status().is_informational()) {
        std::optional<http_client_request_content_signal> signal;
        if (status->status() == http_status::continue_ && stream.continue_pending_) {
            signal = http_client_request_content_signal::continue_;
        }
        publish(detail::http_stream_event_access::make<http_stream_informational_head_event>(static_cast<http_stream_id>(stream_id), std::move(head), signal));
        stream.continue_pending_ = stream.continue_pending_ && !signal;
        return true;
    }
    auto content = stream.remote_content_;
    if (plan.content_semantics() == http_response_content_semantics::connect_tunnel) {
        content.begin_unbounded();
    } else if (plan.content_semantics() == http_response_content_semantics::without_content) {
        content.begin_forbidden();
    } else if (has_length) {
        content.begin_known_length(*length.value());
    } else {
        content.begin_unbounded();
    }
    if (stream_ended && !content.length_complete()) {
        return false;
    }
    if (has_length) {
        detail::http_client_response_head_access::content_length(head, length.value());
    }
    // A final head while Expect still gates the content ends the exchange
    // for it (RFC 9110 §10.1.1).
    const auto signal = stream.continue_pending_ ? std::optional(http_client_request_content_signal::exchange_complete) : std::nullopt;
    publish(detail::http_stream_event_access::make<http_stream_response_head_event>(static_cast<http_stream_id>(stream_id), std::move(head), signal, stream_ended));
    if (stream.continue_pending_) {
        stream.continue_pending_ = false;
        stream.request_content_canceled_ = true;
    }
    stream.remote_content_ = content;
    stream.received_head_ = true;
    stream.metadata_only_ = plan.content_semantics() == http_response_content_semantics::without_content;
    stream.discard_content_ = status->status() == http_status::reset_content && plan.content_semantics() == http_response_content_semantics::with_content;
    if (plan.content_semantics() == http_response_content_semantics::connect_tunnel) {
        stream.tunnel_active_ = true;
        stream.local_content_.begin_unbounded();
    }
    return true;
}

int http3_connection::impl::recv_settings_callback(nghttp3_conn*, const nghttp3_proto_settings* settings, void* user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    if (self.remembered_settings_) {
        const auto& remembered = *self.remembered_settings_;
        if ((remembered.enable_connect_protocol_ && !settings->enable_connect_protocol) || (remembered.h3_datagram_ && !settings->h3_datagram) || settings->max_field_section_size < remembered.max_field_section_size_ || settings->qpack_max_dtable_capacity < remembered.qpack_max_dtable_capacity_ || settings->qpack_blocked_streams < remembered.qpack_blocked_streams_) {
            self.connection_error_ = http3_error_code::settings_error;
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }
    self.peer_settings_ = http3_peer_settings{settings->enable_connect_protocol != 0, settings->h3_datagram != 0, settings->max_field_section_size, settings->qpack_max_dtable_capacity, settings->qpack_blocked_streams};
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
        if (stream == nullptr || stream->read_aborted_) {
            self.publish(http3_deferred_consume_event(public_stream_id, size));
            return;
        }
        if (self.role_ == http_connection_role::client) {
            if (!stream->received_head_ || stream->remote_content_.check_accept(size, false) != detail::http_local_content_check::accepted) {
                self.reject_received_message(stream_id, *stream);
                self.publish(http3_deferred_consume_event(public_stream_id, size));
                return;
            }
            stream->remote_content_.commit(size);
            if (stream->discard_content_) {
                self.publish(http3_deferred_consume_event(public_stream_id, size));
                return;
            }
        }
        const auto data_kind = stream->tunnel_active_ ? http_stream_data_kind::tunnel : http_stream_data_kind::message;
        self.publish(detail::http_stream_event_access::make<http_stream_data_event>(public_stream_id, data_kind, std::string_view(reinterpret_cast<const char*>(data), size), self.own_data_events_, detail::http_received_data_credit_access::make(&self.credit_ledger_.ledger_, public_stream_id, size)));
    });
}

int http3_connection::impl::deferred_consume_callback(nghttp3_conn*, std::int64_t stream_id, std::size_t bytes, void* user_data, void*) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        self.publish(http3_deferred_consume_event(static_cast<http_stream_id>(stream_id), bytes));
    });
}

int http3_connection::impl::begin_section(impl& self, nghttp3_conn* connection, std::int64_t stream_id, bool trailers) noexcept {
    return callback_guard(self, [&] {
        auto& stream = self.ensure_stream(stream_id);
        if (stream.building_fields_ || stream.building_request_slices_) {
            throw std::logic_error("overlapping nghttp3 header callbacks");
        }
        const auto result = nghttp3_conn_set_stream_user_data(connection, stream_id, &stream);
        if (result != 0) {
            throw std::logic_error("failed to bind nghttp3 stream state");
        }
        stream.building_field_count_ = 0;
        stream.building_header_size_ = detail::binary_field_section_size(self.max_field_section_size_);
        if (stream.read_aborted_) {
            return;
        }
        if (!trailers && self.role_ == http_connection_role::server) {
            stream.building_request_slices_.emplace();
            stream.building_request_slices_->reserve(16);
            stream.building_request_storage_.clear();
            stream.building_request_storage_.reserve(256);
        } else {
            stream.building_fields_.emplace();
            stream.building_fields_->reserve(trailers ? 4 : 16);
        }
        stream.building_trailers_ = trailers;
        stream.building_status_.reset();
        stream.building_status_invalid_ = false;
        ++self.active_header_blocks_;
        self.observe_field(stream_id, stream, http3_field_observation_phase::begin, 0);
    });
}

int http3_connection::impl::begin_headers_callback(nghttp3_conn* connection, std::int64_t stream_id, void* user_data, void*) noexcept {
    return begin_section(*static_cast<impl*>(user_data), connection, stream_id, false);
}

int http3_connection::impl::begin_trailers_callback(nghttp3_conn* connection, std::int64_t stream_id, void* user_data, void*) noexcept {
    return begin_section(*static_cast<impl*>(user_data), connection, stream_id, true);
}

int http3_connection::impl::recv_header_callback(nghttp3_conn*, std::int64_t stream_id, std::int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
    if (stream != nullptr && stream->read_aborted_) {
        const auto name_view = rcbuf_view(name);
        const auto value_view = rcbuf_view(value);
        const auto field_index = stream->building_field_count_++;
        self.observe_field(stream_id, *stream, http3_field_observation_phase::field, field_index, name_view, value_view);
        if (!stream->building_header_size_.add(name_view, value_view)) {
            self.connection_error_ = http3_error_code::excessive_load;
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
        return 0;
    }
    if (stream == nullptr || (!stream->building_fields_ && !stream->building_request_slices_)) {
        self.callback_error_ = std::make_exception_ptr(std::logic_error("nghttp3 header callback without section"));
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    const auto name_view = rcbuf_view(name);
    const auto value_view = rcbuf_view(value);
    const auto field_index = stream->building_field_count_++;
    self.observe_field(stream_id, *stream, http3_field_observation_phase::field, field_index, name_view, value_view);
    if (!stream->building_header_size_.add(name_view, value_view)) {
        self.connection_error_ = http3_error_code::excessive_load;
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    if (stream->building_request_slices_) {
        const auto& storage = stream->building_request_storage_;
        constexpr auto max_u32 = static_cast<std::size_t>((std::numeric_limits<std::uint32_t>::max)());
        if (name_view.size() > max_u32 - storage.size() || value_view.size() > max_u32 - storage.size() - name_view.size()) {
            self.connection_error_ = http3_error_code::excessive_load;
            return NGHTTP3_ERR_CALLBACK_FAILURE;
        }
    }
    return callback_guard(self, [&] {
        if (!stream->building_trailers_ && self.role_ == http_connection_role::client && field_index == 0) {
            if (name_view != ":status") {
                stream->building_status_invalid_ = true;
                return;
            }
            stream->building_status_ = http_received_status::try_parse(value_view);
            if (!stream->building_status_) {
                stream->building_status_invalid_ = true;
            }
            return;
        }
        if (stream->building_request_slices_) {
            auto& storage = stream->building_request_storage_;
            detail::reserve_geometric(storage, storage.size() + name_view.size() + value_view.size());
            const auto name_offset = static_cast<std::uint32_t>(storage.size());
            storage.append(name_view);
            const auto value_offset = static_cast<std::uint32_t>(storage.size());
            storage.append(value_view);
            detail::reserve_geometric(*stream->building_request_slices_, stream->building_request_slices_->size() + 1);
            stream->building_request_slices_->push_back(http3_request_head::field_slice{
                .name_offset_ = name_offset,
                .name_size_ = static_cast<std::uint32_t>(name_view.size()),
                .value_offset_ = value_offset,
                .value_size_ = static_cast<std::uint32_t>(value_view.size()),
            });
            if (name_view == ":method") {
                stream->request_method_ = classify_http_method(value_view);
                stream->connect_ = value_view == "CONNECT";
            } else if (name_view == ":protocol") {
                stream->websocket_ = http_canonical_extended_connect_protocol(value_view) == "websocket";
            }
            return;
        }
        stream->building_fields_->emplace_back(name_view, value_view);
    });
}

void http3_connection::impl::receive_section(std::int64_t stream_id, stream_state& stream, std::vector<http_header> fields, std::optional<http_received_status> status, bool status_invalid, bool trailers, bool stream_ended) {
    if (stream.read_aborted_) {
        return;
    }
    if (role_ == http_connection_role::client) {
        const bool valid = trailers ? validate_received_response_trailers(stream, fields) : publish_received_response_head(stream_id, stream, fields, status, status_invalid, stream_ended);
        if (!valid) {
            reject_received_message(stream_id, stream);
        } else {
            ++received_stream_progress_;
            if (trailers) {
                stream.received_trailers_ = std::move(fields);
            }
        }
        return;
    }
    if (!validate_received_request_trailers(stream, fields)) {
        reject_received_message(stream_id, stream);
        return;
    }
    ++received_stream_progress_;
    stream.received_trailers_ = std::move(fields);
}

void http3_connection::impl::receive_request_head_section(std::int64_t stream_id, stream_state& stream, std::string storage, std::vector<http3_request_head::field_slice> slices, bool stream_ended) {
    if (stream.read_aborted_) {
        return;
    }
    stream.received_head_ = true;
    auto head = http3_request_head::try_parse(static_cast<http_stream_id>(stream_id), std::move(storage), std::move(slices), stream_ended, stream.early_data_, request_target_policy_);
    if (!head) {
        reject_received_message(stream_id, stream);
        return;
    }
    ++received_stream_progress_;
    stream.tunnel_active_ = head->connect();
    // RFC 9220 uses the extended CONNECT request in place of the HTTP/1
    // key exchange.
    stream.websocket_bootstrap_ = head->connect() && http_canonical_extended_connect_protocol(head->protocol()) == "websocket" && !head->stream_ended() && (!head->declared_content_length().has_value() || *head->declared_content_length() == 0);
    publish(http3_request_head_event(std::move(*head)));
}

int http3_connection::impl::end_headers_callback(nghttp3_conn*, std::int64_t stream_id, int fin, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream != nullptr && stream->read_aborted_) {
            self.abandon_header_block(*stream);
            return;
        }
        if (stream == nullptr || (!stream->building_fields_ && !stream->building_request_slices_)) {
            throw std::logic_error("nghttp3 ended unknown field section");
        }
        self.observe_field(stream_id, *stream, http3_field_observation_phase::end, stream->building_field_count_);
        if (stream->building_request_slices_) {
            auto storage = std::move(stream->building_request_storage_);
            auto slices = std::move(*stream->building_request_slices_);
            self.abandon_header_block(*stream);
            self.receive_request_head_section(stream_id, *stream, std::move(storage), std::move(slices), fin != 0);
            return;
        }
        auto fields = std::move(*stream->building_fields_);
        const auto status = stream->building_status_;
        const bool status_invalid = stream->building_status_invalid_;
        const bool trailers = stream->building_trailers_;
        self.abandon_header_block(*stream);
        self.receive_section(stream_id, *stream, std::move(fields), status, status_invalid, trailers, fin != 0);
    });
}

int http3_connection::impl::stop_sending_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    if (self.suppress_transport_callbacks_) {
        return 0;
    }
    return callback_guard(self, [&] {
        if (auto* stream = self.find_stream(stream_id); stream != nullptr) {
            stream->read_aborted_ = true;
            self.abandon_header_block(*stream);
            if (!stream->abort_source_) {
                stream->abort_source_ = http_stream_close_source::local;
            }
        }
        self.publish_action(stream_id, http3_transport_action::stop_sending, static_cast<http3_error_code>(error), http3_transport_action_origin::local);
    });
}

int http3_connection::impl::reset_stream_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    if (self.suppress_transport_callbacks_) {
        return 0;
    }
    return callback_guard(self, [&] {
        if (auto* stream = self.find_stream(stream_id); stream != nullptr) {
            stream->write_aborted_ = true;
            stream->body_.clear();
            stream->pending_bytes_ = 0;
            if (!stream->abort_source_) {
                stream->abort_source_ = http_stream_close_source::local;
            }
        }
        self.publish_action(stream_id, http3_transport_action::reset_stream, static_cast<http3_error_code>(error), http3_transport_action_origin::local);
    });
}

int http3_connection::impl::end_stream_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream == nullptr || stream->read_aborted_) {
            return;
        }
        if (self.role_ == http_connection_role::client && (!stream->received_head_ || !stream->remote_content_.length_complete())) {
            self.reject_received_message(stream_id, *stream);
            return;
        }
        ++self.received_stream_progress_;
        auto trailers = std::exchange(stream->received_trailers_, std::vector<http_header>{});
        self.publish(detail::http_stream_event_access::make<http_stream_message_end_event>(static_cast<http_stream_id>(stream_id), std::move(trailers), stream->metadata_only_ ? http_message_content_semantics::metadata_only : http_message_content_semantics::content));
    });
}

void http3_connection::impl::report_goaway_unprocessed(std::int64_t goaway_id) {
    std::array<std::int64_t, 32> inline_ids{};
    std::size_t inline_count = 0;
    std::vector<std::int64_t> overflow_ids;
    streams_.for_each([&](std::int64_t stream_id, const stream_state& stream) {
        if ((stream_id & 3) != 0 || stream_id < goaway_id || !stream.head_submitted() || stream.unprocessed_) {
            return;
        }
        if (!overflow_ids.empty()) {
            overflow_ids.push_back(stream_id);
        } else if (inline_count < inline_ids.size()) {
            inline_ids[inline_count++] = stream_id;
        } else {
            overflow_ids.reserve(streams_.size());
            overflow_ids.assign(inline_ids.begin(), inline_ids.end());
            overflow_ids.push_back(stream_id);
        }
    });
    const std::span<std::int64_t> ids = overflow_ids.empty() ? std::span<std::int64_t>(inline_ids.data(), inline_count) : std::span<std::int64_t>(overflow_ids);
    std::sort(ids.begin(), ids.end());
    for (const auto stream_id : ids) {
        auto& stream = *streams_.find(stream_id);
        report_unprocessed(stream_id, stream, !stream.read_aborted_, !stream.write_aborted_);
    }
}

int http3_connection::impl::shutdown_callback(nghttp3_conn*, std::int64_t id, void* user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        const bool client = self.role_ == http_connection_role::client;
        const auto cutoff = static_cast<http_stream_id>(id);
        const bool notice = cutoff == (client ? NGHTTP3_SHUTDOWN_NOTICE_STREAM_ID : NGHTTP3_SHUTDOWN_NOTICE_PUSH_ID);
        self.peer_draining_ = true;
        self.publish(http3_goaway_event(notice ? std::nullopt : std::optional<http_stream_id>(cutoff)));
        // A server's notice is still an inclusive cutoff at the last request ID.
        if (client && (!notice || self.streams_.contains(id))) {
            self.report_goaway_unprocessed(id);
        }
    });
}

int http3_connection::impl::recv_origin_callback(nghttp3_conn*, const std::uint8_t* origin, std::size_t size, void* user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    if (size > self.max_field_section_size_ || self.building_origin_bytes_ > self.max_field_section_size_ - size) {
        self.connection_error_ = http3_error_code::excessive_load;
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    return callback_guard(self, [&] {
        if (!self.building_origins_) {
            self.building_origins_.emplace();
        }
        self.building_origin_bytes_ += size;
        const std::string_view candidate(reinterpret_cast<const char*>(origin), size);
        if (is_valid_http_serialized_origin(candidate)) {
            self.building_origins_->origins_.emplace_back(candidate);
        }
    });
}

int http3_connection::impl::end_origin_callback(nghttp3_conn*, void* user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        if (!self.building_origins_) {
            self.building_origins_.emplace();
        }
        self.publish(std::move(*self.building_origins_));
        self.building_origins_.reset();
        self.building_origin_bytes_ = 0;
    });
}

int http3_connection::impl::stream_close_callback(nghttp3_conn*, std::uint32_t flags, std::int64_t stream_id, std::uint64_t receive_error, std::uint64_t send_error, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        const auto* stream = stream_user_data != nullptr ? static_cast<const stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream != nullptr && stream->unprocessed_) {
            return;
        }
        const bool has_rx = (flags & NGHTTP3_STREAM_CLOSE_FLAG_RX_APP_ERROR_CODE_SET) != 0;
        const bool has_tx = (flags & NGHTTP3_STREAM_CLOSE_FLAG_TX_APP_ERROR_CODE_SET) != 0;
        if (!has_rx && !has_tx) {
            // Clean FIN+FIN retirement publishes no stream_closed event,
            // matching HTTP/2.
            return;
        }
        std::uint64_t error_code = NGHTTP3_H3_NO_ERROR;
        if (has_rx && receive_error != NGHTTP3_H3_NO_ERROR) {
            error_code = receive_error;
        } else if (has_tx && send_error != NGHTTP3_H3_NO_ERROR) {
            error_code = send_error;
        } else if (has_rx) {
            error_code = receive_error;
        } else {
            error_code = send_error;
        }
        const auto source = stream != nullptr && stream->abort_source_.has_value() ? *stream->abort_source_ : (has_rx ? http_stream_close_source::peer : http_stream_close_source::local);
        self.publish(detail::http_stream_event_access::make<http_stream_closed_event>(static_cast<http_stream_id>(stream_id), error_code, source));
    });
}

http3_transport_status http3_connection::impl::publish_peer_termination(std::int64_t stream_id, std::optional<http3_error_code> peer_error, http3_transport_action action, bool read_open, bool write_open) {
    if (!peer_error.has_value()) {
        return http3_transport_status::accepted;
    }
    reset_drained_events(true);
    try {
        auto* stream = find_stream(stream_id);
        if (stream != nullptr && stream->unprocessed_) {
            return http3_transport_status::accepted;
        }
        if (role_ == http_connection_role::client && stream != nullptr && *peer_error == http3_error_code::request_rejected && stream->head_submitted() && !stream->received_head_) {
            report_unprocessed(stream_id, *stream, read_open && action == http3_transport_action::stop_sending, write_open && action == http3_transport_action::reset_stream);
            return http3_transport_status::accepted;
        }
        publish_action(stream_id, action, *peer_error, http3_transport_action_origin::peer);
    } catch (...) {
        connection_error_ = http3_error_code::internal_error;
        throw;
    }
    return http3_transport_status::accepted;
}

}  // namespace ruvia
