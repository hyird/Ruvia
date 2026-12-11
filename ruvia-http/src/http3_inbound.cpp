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
#include "ruvia/http_field_section_budget.h"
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
    stream.local_abort_error_ = http3_error_code::message_error;
    abort_stream_read(stream_id, stream);
    abort_stream_write(stream_id, stream);
    if (!stream.abort_source_) {
        stream.abort_source_ = http_stream_close_source::local;
    }
    publish_action(stream_id, http3_transport_action::stop_sending, http3_error_code::message_error, http3_transport_action_origin::local);
    publish_action(stream_id, http3_transport_action::reset_stream, http3_error_code::message_error, http3_transport_action_origin::local);
}

void http3_connection::impl::report_unprocessed(std::int64_t stream_id, stream_state& stream, open_stream_halves open_halves) {
    stream.unprocessed_ = true;
    if (open_halves.read_) {
        abort_stream_read(stream_id, stream);
    } else {
        stream.read_aborted_ = true;
        abandon_header_block(stream);
    }
    publish(detail::http_stream_event_access::make<http_stream_request_unprocessed_event>(static_cast<http_stream_id>(stream_id)));
    if (open_halves.read_) {
        publish_action(stream_id, http3_transport_action::stop_sending, http3_error_code::request_cancelled, http3_transport_action_origin::local);
    }
    if (open_halves.write_) {
        abort_stream_write(stream_id, stream);
        publish_action(stream_id, http3_transport_action::reset_stream, http3_error_code::request_cancelled, http3_transport_action_origin::local);
    }
}

bool http3_connection::impl::publish_received_response_head(std::int64_t stream_id, stream_state& stream, http_field_block fields, std::optional<http_received_status> status, detail::http_content_length_state length, bool stream_ended) {
    if (stream.received_head_ || !status || fields.size() > max_http_header_fields) {
        return false;
    }
    const auto response_status = status->status();
    const bool informational = response_status.is_informational();
    if (response_status == http_status::switching_protocols || (informational && stream_ended)) {
        return false;
    }
    const auto plan = plan_http_response_body(stream.request_method_, response_status);
    auto head = detail::http_client_response_head_access::make(*status, http_protocol_version::http3);
    if (!fields.empty()) {
        detail::http_client_response_head_access::headers(head) = std::move(fields);
    }
    // Commit the gate only after its event is queued successfully.
    auto request_continue_gate = stream.request_continue_gate_;
    if (informational) {
        const auto signal = request_continue_gate.on_informational(response_status);
        publish(detail::http_stream_event_access::make<http_stream_informational_head_event>(static_cast<http_stream_id>(stream_id), std::move(head), signal));
        stream.received_informational_head_ = true;
        stream.request_continue_gate_ = request_continue_gate;
        return true;
    }
    const auto declared_length = length.value();
    auto content = stream.remote_content_;
    if (plan.content_semantics() == http_response_content_semantics::connect_tunnel) {
        content.begin_unbounded();
    } else if (plan.content_semantics() == http_response_content_semantics::without_content) {
        content.begin_forbidden();
    } else if (declared_length) {
        content.begin_known_length(*declared_length);
    } else {
        content.begin_unbounded();
    }
    if (stream_ended && !content.length_complete()) {
        return false;
    }
    if (declared_length) {
        detail::http_client_response_head_access::content_length(head, declared_length);
    }
    const auto signal = request_continue_gate.on_final();
    publish(detail::http_stream_event_access::make<http_stream_response_head_event>(static_cast<http_stream_id>(stream_id), std::move(head), signal, stream_ended));
    stream.request_continue_gate_ = request_continue_gate;
    stream.remote_content_ = content;
    stream.received_head_ = true;
    stream.metadata_only_ = plan.content_semantics() == http_response_content_semantics::without_content;
    stream.discard_content_ = response_status == http_status::reset_content && plan.content_semantics() == http_response_content_semantics::with_content;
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
        if (self.role_ == http_connection_role::server && stream->is_connect_request() && !stream->tunnel_active_) {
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
        auto credit = detail::http_received_data_credit_access::make(&self.credit_ledger_.ledger_, public_stream_id, size);
        // DATA delivered while reading the QPACK encoder stream comes from
        // nghttp3's buffered request input, which it frees before returning.
        const bool own_payload = self.own_data_events_ || self.input_stream_id_ != stream_id;
        self.publish(detail::http_stream_event_access::make<http_stream_data_event>(public_stream_id, data_kind, byte_view(reinterpret_cast<const std::byte*>(data), size), own_payload, std::move(credit)));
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
        if (stream.building_fields_ || stream.building_request_) {
            throw std::logic_error("overlapping nghttp3 header callbacks");
        }
        const auto result = nghttp3_conn_set_stream_user_data(connection, stream_id, &stream);
        if (result != 0) {
            throw std::logic_error("failed to bind nghttp3 stream state");
        }
        stream.building_field_count_ = 0;
        stream.building_header_size_ = detail::binary_field_section_size(self.max_field_section_size_);
        stream.building_trailers_ = trailers;
        stream.building_section_observed_ = true;
        self.observe_field(stream_id, stream, http3_field_observation_phase::begin, 0);
        if (stream.read_aborted_) {
            return;
        }
        if (!trailers && self.role_ == http_connection_role::server) {
            stream.building_request_.emplace(static_cast<http_stream_id>(stream_id), http_protocol_version::http3, false, stream.early_data_, true);
        } else {
            stream.building_fields_.emplace();
            if (!trailers) {
                stream.building_fields_->reserve(16, 256);
            }
        }
        if (trailers) {
            stream.building_trailer_budget_ = http_trailer_section_budget();
        }
        stream.building_status_.reset();
        stream.building_content_length_ = {};
        stream.building_response_semantics_ = http_response_content_semantics::with_content;
        stream.building_saw_regular_header_ = false;
        ++self.active_header_blocks_;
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
    if (stream == nullptr || (!stream->read_aborted_ && !stream->building_fields_ && !stream->building_request_)) {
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
    // QPACK can still deliver fields for an aborted read. Count and observe
    // them above, but do not buffer or retain invalid/excessive sections.
    if (stream->read_aborted_) {
        return 0;
    }
    return callback_guard(self, [&] {
        if (stream->building_trailers_) {
            switch (detail::classify_received_binary_trailer(stream->building_trailer_budget_, self.role_, name_view, value_view)) {
                case detail::binary_trailer_field_disposition::retain:
                    stream->building_fields_->append(name_view, value_view);
                    break;
                case detail::binary_trailer_field_disposition::discard:
                    break;
                case detail::binary_trailer_field_disposition::reject:
                    self.reject_received_message(stream_id, *stream);
                    break;
            }
            return;
        }
        if (stream->building_request_) {
            if (!stream->building_request_->accept_header(name_view, value_view, self.request_target_policy_)) {
                self.reject_received_message(stream_id, *stream);
            }
            return;
        }
        if (name_view.empty()) {
            self.reject_received_message(stream_id, *stream);
            return;
        }
        if (name_view.front() == ':') {
            if (name_view != ":status" || stream->building_status_.has_value() || stream->building_saw_regular_header_) {
                self.reject_received_message(stream_id, *stream);
                return;
            }
            const auto status = http_received_status::try_parse(value_view);
            if (!status || status->status() == http_status::switching_protocols) {
                self.reject_received_message(stream_id, *stream);
                return;
            }
            stream->building_status_ = *status;
            stream->building_response_semantics_ = detail::classify_http_response_content_semantics(stream->request_method_, status->status());
            return;
        }
        if (!stream->building_status_.has_value() || !detail::is_valid_binary_field_name(name_view) || !is_valid_http_header_value(value_view) || detail::is_forbidden_http_binary_response_field(name_view)) {
            self.reject_received_message(stream_id, *stream);
            return;
        }
        stream->building_saw_regular_header_ = true;
        const bool parse_length = !stream->building_status_->status().is_informational() && stream->building_response_semantics_ != http_response_content_semantics::connect_tunnel;
        if (parse_length && detail::classify_http_field(name_view) == detail::http_field_kind::content_length && stream->building_content_length_.parse_field(value_view) != detail::http_content_length_parse_status::ok) {
            self.reject_received_message(stream_id, *stream);
            return;
        }
        if (stream->building_fields_->size() >= max_http_header_fields) {
            self.reject_received_message(stream_id, *stream);
            return;
        }
        stream->building_fields_->append(name_view, value_view);
    });
}

void http3_connection::impl::finalize_request_head_section(std::int64_t stream_id, stream_state& stream, detail::binary_request_head_decoder decoder, bool stream_ended) {
    if (stream.read_aborted_) {
        return;
    }
    const detail::binary_request_head_decoder::completion_options completion{
        .enable_connect_protocol_ = enable_connect_protocol_,
        .peer_settings_known_ = true,
        .stream_ended_ = stream_ended,
    };
    if (!decoder.finalize(completion, request_target_policy_)) {
        reject_received_message(stream_id, stream);
        return;
    }
    stream.received_head_ = true;
    ++received_stream_progress_;
    stream.request_method_ = decoder.known_method();
    stream.tunnel_active_ = stream.is_connect_request();
    // RFC 9220 uses the extended CONNECT request in place of the HTTP/1
    // key exchange.
    stream.websocket_bootstrap_ = decoder.websocket_requested() && !stream_ended;
    publish(std::move(decoder).take_event());
}

int http3_connection::impl::end_headers_callback(nghttp3_conn*, std::int64_t stream_id, int fin, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream != nullptr && stream->read_aborted_) {
            if (stream->building_section_observed_) {
                self.observe_field(stream_id, *stream, http3_field_observation_phase::end, stream->building_field_count_);
                stream->building_section_observed_ = false;
            }
            self.abandon_header_block(*stream);
            return;
        }
        if (stream == nullptr || (!stream->building_fields_ && !stream->building_request_)) {
            throw std::logic_error("nghttp3 ended unknown field section");
        }
        stream->building_section_observed_ = false;
        self.observe_field(stream_id, *stream, http3_field_observation_phase::end, stream->building_field_count_);
        if (stream->building_request_) {
            auto decoder = std::move(*stream->building_request_);
            self.abandon_header_block(*stream);
            self.finalize_request_head_section(stream_id, *stream, std::move(decoder), fin != 0);
            return;
        }
        auto fields = std::move(*stream->building_fields_);
        const auto status = stream->building_status_;
        const auto content_length = stream->building_content_length_;
        const bool trailers = stream->building_trailers_;
        self.abandon_header_block(*stream);
        if (trailers) {
            // A failed CONNECT can have a normal response body; the successful
            // tunnel and the CONNECT request itself cannot carry trailers.
            if (!stream->received_head_ || stream->tunnel_active_ || (self.role_ == http_connection_role::server && stream->is_connect_request()) || (self.role_ == http_connection_role::client && !stream->remote_content_.length_complete())) {
                self.reject_received_message(stream_id, *stream);
                return;
            }
            stream->received_trailers_ = std::move(fields);
        } else if (!self.publish_received_response_head(stream_id, *stream, std::move(fields), status, content_length, fin != 0)) {
            self.reject_received_message(stream_id, *stream);
            return;
        }
        ++self.received_stream_progress_;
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
            self.abort_stream_write(stream_id, *stream);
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
        stream->read_finished_ = true;
        ++self.received_stream_progress_;
        if (self.role_ == http_connection_role::server && stream->is_connect_request() && !stream->tunnel_active_) {
            return;
        }
        if (stream->tunnel_active_) {
            self.publish(detail::http_stream_event_access::make<http_stream_tunnel_end_event>(static_cast<http_stream_id>(stream_id)));
            return;
        }
        auto trailers = std::exchange(stream->received_trailers_, http_field_block{});
        self.publish(detail::http_stream_event_access::make<http_stream_message_end_event>(static_cast<http_stream_id>(stream_id), std::move(trailers), stream->metadata_only_ ? http_message_content_semantics::metadata_only : http_message_content_semantics::content));
    });
}

void http3_connection::impl::report_goaway_unprocessed(std::int64_t goaway_id) {
    struct candidate final {
        std::int64_t id_;
        stream_state* state_;
    };
    std::array<candidate, 32> inline_candidates{};
    std::size_t inline_count = 0;
    std::vector<candidate> overflow;
    streams_.for_each([&](std::int64_t stream_id, stream_state& stream) {
        if ((stream_id & 3) != 0 || stream_id < goaway_id || !stream.head_submitted() || stream.unprocessed_ || stream.received_any_response_head()) {
            return;
        }
        const candidate entry{stream_id, &stream};
        if (!overflow.empty()) {
            overflow.push_back(entry);
        } else if (inline_count < inline_candidates.size()) {
            inline_candidates[inline_count++] = entry;
        } else {
            overflow.reserve(2 * inline_candidates.size());
            overflow.assign(inline_candidates.begin(), inline_candidates.end());
            overflow.push_back(entry);
        }
    });
    const auto candidates = overflow.empty() ? std::span(inline_candidates).first(inline_count) : std::span(overflow);
    std::ranges::sort(candidates, {}, &candidate::id_);
    // Reporting queues events without erasing any stream.
    for (const auto& entry : candidates) {
        auto& stream = *entry.state_;
        report_unprocessed(entry.id_, stream, {.read_ = stream.read_open_on_transport(), .write_ = stream.write_open_on_transport()});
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
            if (stream != nullptr && stream->local_abort_error_.has_value()) {
                const auto source = stream->abort_source_.value_or(http_stream_close_source::local);
                self.publish(detail::http_stream_event_access::make<http_stream_closed_event>(static_cast<http_stream_id>(stream_id), static_cast<std::uint64_t>(*stream->local_abort_error_), source));
            }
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

http3_transport_status http3_connection::impl::publish_peer_termination(std::int64_t stream_id, std::optional<http3_error_code> peer_error, http3_transport_action action, open_stream_halves remaining_open) {
    if (!peer_error.has_value()) {
        return http3_transport_status::accepted;
    }
    reset_drained_events(true);
    try {
        auto* stream = find_stream(stream_id);
        if (stream != nullptr && stream->unprocessed_) {
            return http3_transport_status::accepted;
        }
        if (role_ == http_connection_role::client && stream != nullptr && *peer_error == http3_error_code::request_rejected && stream->head_submitted() && !stream->received_any_response_head()) {
            report_unprocessed(stream_id, *stream, remaining_open);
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
