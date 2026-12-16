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
#include <variant>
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

void http3_connection::impl::observe_field(stream_state& stream, http3_field_observation_phase phase, std::string_view name, std::string_view value) const noexcept {
    if (field_observer_ == nullptr || !stream.decoding_section_) {
        return;
    }
    if (phase == http3_field_observation_phase::begin) {
        stream.building_field_count_ = 0;
    }
    const auto index = stream.building_field_count_;
    if (phase == http3_field_observation_phase::field) {
        ++stream.building_field_count_;
    }
    field_observer_(observer_context_,
        http3_field_metadata{
            .stream_id_ = static_cast<http_stream_id>(stream.id_),
            .section_ = *stream.decoding_section_,
            .field_index_ = index,
            .phase_ = phase,
            .name_ = name,
            .value_ = value,
        });
}

void http3_connection::impl::check_raw_qpack_field(stream_state& stream, std::string_view name, std::string_view value) {
    if (!stream.raw_qpack_in_trailers_ && role_ == http_connection_role::client && name == ":status" && value.size() == 3 && value.front() == '1') {
        stream.raw_qpack_saw_1xx_ = true;
    }
    if (stream.raw_qpack_rejected_) {
        return;
    }
    // Catch every RFC 9114 §4.2 / RFC 9110 §5.5 malformed header that nghttp3's
    // internal nghttp3_http_on_header silently strips via NGHTTP3_ERR_REMOVE_HTTP_HEADER.
    const bool malformed_name = name.empty() || (name.front() != ':' && detail::parse_binary_field_name(name) == nullptr);
    const bool malformed_value = !is_valid_http_header_value(value);
    const bool malformed_host = !stream.raw_qpack_in_trailers_ && role_ == http_connection_role::server && name == "host" && !detail::is_valid_host_header(value);
    if (malformed_name || malformed_value || malformed_host) {
        stream.raw_qpack_rejected_ = true;
        if (field_observer_ != nullptr && !stream.raw_qpack_rejected_field_) {
            stream.raw_qpack_rejected_field_.emplace(std::string(name), std::string(value));
        }
    }
}

void http3_connection::impl::inspect_qpack_headers(stream_state& stream, std::span<const std::byte> bytes, bool frame_ended) {
    if (!qpack_inspector_ || stream.read_aborted_) {
        return;
    }
    if (!stream.qpack_sctx_) {
        nghttp3_qpack_stream_context* raw_sctx = nullptr;
        const int rc = nghttp3_qpack_stream_context_new(&raw_sctx, stream.id_, &memory_table_);
        if (rc != 0) {
            if (rc == NGHTTP3_ERR_NOMEM) {
                memory_->rethrow_allocation_failure();
            }
            return;
        }
        stream.qpack_sctx_.reset(raw_sctx);
    }
    const auto decode_span = [&](std::span<const std::byte> input, bool fin, std::size_t& consumed) -> bool {
        consumed = 0;
        const auto* data = reinterpret_cast<const std::uint8_t*>(input.data());
        std::size_t offset = 0;
        while (offset < input.size() || fin) {
            nghttp3_qpack_nv nv{};
            std::uint8_t flags = 0;
            const auto nread = nghttp3_qpack_decoder_read_request(qpack_inspector_.get(), stream.qpack_sctx_.get(), &nv, &flags, data + offset, input.size() - offset, fin ? 1 : 0);
            if (nread < 0) {
                if (nread == NGHTTP3_ERR_NOMEM) {
                    memory_->rethrow_allocation_failure();
                }
                return false;
            }
            offset += static_cast<std::size_t>(nread);
            consumed = offset;
            if ((flags & NGHTTP3_QPACK_DECODE_FLAG_EMIT) != 0) {
                const auto name_view = rcbuf_view(nv.name);
                const auto value_view = rcbuf_view(nv.value);
                check_raw_qpack_field(stream, name_view, value_view);
                nghttp3_rcbuf_decref(nv.name);
                nghttp3_rcbuf_decref(nv.value);
            }
            if ((flags & NGHTTP3_QPACK_DECODE_FLAG_BLOCKED) != 0) {
                return true;
            }
            if ((flags & NGHTTP3_QPACK_DECODE_FLAG_FINAL) != 0) {
                nghttp3_qpack_stream_context_reset(stream.qpack_sctx_.get());
                if (!stream.raw_qpack_in_trailers_ && !stream.raw_qpack_saw_1xx_) {
                    stream.raw_qpack_in_trailers_ = true;
                }
                stream.raw_qpack_saw_1xx_ = false;
                return false;
            }
            if (nread == 0) {
                break;
            }
        }
        return false;
    };

    const auto max_blocked_bytes = (std::max)(max_field_section_size_, std::uint64_t{65536}) * 2;
    if (stream.blocked_qpack_) {
        if (bytes.size() > max_blocked_bytes - stream.blocked_qpack_headers_.size()) {
            stream.raw_qpack_rejected_ = true;
            return;
        }
        stream.blocked_qpack_headers_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        stream.blocked_qpack_fin_ = stream.blocked_qpack_fin_ || frame_ended;
        return;
    }

    std::size_t consumed = 0;
    const bool blocked = decode_span(bytes, frame_ended, consumed);
    if (blocked) {
        const auto suffix = bytes.subspan(consumed);
        if (suffix.size() > max_blocked_bytes) {
            stream.raw_qpack_rejected_ = true;
            return;
        }
        stream.blocked_qpack_headers_.assign(reinterpret_cast<const char*>(suffix.data()), suffix.size());
        stream.blocked_qpack_ = true;
        stream.blocked_qpack_fin_ = frame_ended;
        ++blocked_qpack_stream_count_;
    }
}

void http3_connection::impl::drain_blocked_qpack_streams() {
    if (blocked_qpack_stream_count_ == 0 || !qpack_inspector_) {
        return;
    }
    streams_.for_each([this](stream_state& stream) {
        if (!stream.blocked_qpack_ || stream.read_aborted_) {
            return;
        }
        auto pending = std::move(stream.blocked_qpack_headers_);
        stream.blocked_qpack_headers_.clear();
        stream.blocked_qpack_ = false;
        const bool fin = std::exchange(stream.blocked_qpack_fin_, false);
        if (blocked_qpack_stream_count_ > 0) {
            --blocked_qpack_stream_count_;
        }
        inspect_qpack_headers(stream, std::span<const std::byte>(reinterpret_cast<const std::byte*>(pending.data()), pending.size()), fin);
    });
}

void http3_connection::impl::inspect_inbound_stream(std::int64_t stream_id, std::span<const std::byte> bytes) {
    if (bytes.empty()) {
        return;
    }
    const auto observe_frame = [&](std::uint64_t type, std::uint64_t length) noexcept {
        if (frame_observer_ != nullptr) {
            frame_observer_(observer_context_,
                http3_frame_metadata{
                    .observation_sequence_ = frame_observation_sequence_++,
                    .stream_id_ = static_cast<http_stream_id>(stream_id),
                    .type_ = static_cast<http3_frame_type>(type),
                    .payload_length_ = length,
                });
        }
    };
    const bool unidirectional = (stream_id & 0x2) != 0;
    if (unidirectional) {
        const bool peer_uni = role_ == http_connection_role::server ? (stream_id & 0x3) == 2 : (stream_id & 0x3) == 3;
        if (!peer_uni) {
            return;
        }
        auto* scanner = uni_scanners_.find(stream_id);
        if (scanner == nullptr) {
            scanner = uni_scanners_.try_emplace(stream_id, false).first;
        }
        scanner->scan(bytes, observe_frame, [&](std::uint64_t type, std::span<const std::byte> payload, bool) {
            if (type == detail::http3_received_frame_scanner::qpack_encoder_payload_type && qpack_inspector_ && !payload.empty()) {
                const auto rc = nghttp3_qpack_decoder_read_encoder(qpack_inspector_.get(), reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
                if (rc == NGHTTP3_ERR_NOMEM) {
                    memory_->rethrow_allocation_failure();
                }
                if (rc >= 0) {
                    drain_blocked_qpack_streams();
                }
            }
        });
        return;
    }
    if ((stream_id & 0x3) != 0) {
        return;
    }
    auto* stream = find_stream(stream_id);
    if (stream == nullptr) {
        if (role_ == http_connection_role::client) {
            return;
        }
        stream = &ensure_stream(stream_id);
    }
    stream->frame_scanner_.scan(bytes, observe_frame, [&](std::uint64_t type, std::span<const std::byte> payload, bool frame_ended) {
        if (type == static_cast<std::uint64_t>(http3_frame_type::headers)) {
            inspect_qpack_headers(*stream, payload, frame_ended);
        } else if (type == static_cast<std::uint64_t>(http3_frame_type::data) && !stream->raw_qpack_in_trailers_) {
            stream->raw_qpack_in_trailers_ = true;
        }
    });
}

void http3_connection::impl::reject_received_message(stream_state& stream) {
    if (stream.read_aborted_) {
        return;
    }
    stream.rejected_message_ = true;
    progress_.mark_stream(static_cast<http_stream_id>(stream.id_));
    abort_stream_read(stream);
    abort_stream_write(stream);
    if (!stream.abort_source_) {
        stream.abort_source_ = http_stream_close_source::local;
    }
    publish_action(stream.id_, http3_transport_action::stop_sending, http3_error_code::message_error, http3_transport_action_origin::local);
    publish_action(stream.id_, http3_transport_action::reset_stream, http3_error_code::message_error, http3_transport_action_origin::local);
}

void http3_connection::impl::report_unprocessed(stream_state& stream, open_stream_halves open_halves) {
    stream.unprocessed_ = true;
    const auto public_id = static_cast<http_stream_id>(stream.id_);
    progress_.mark_stream(public_id);
    if (open_halves.read_) {
        abort_stream_read(stream);
    } else {
        stream.read_aborted_ = true;
        abandon_header_block(stream);
    }
    events_.push(detail::http_stream_event_access::make<http_stream_request_unprocessed_event>(public_id));
    if (open_halves.read_) {
        publish_action(stream.id_, http3_transport_action::stop_sending, http3_error_code::request_cancelled, http3_transport_action_origin::local);
    }
    if (open_halves.write_) {
        abort_stream_write(stream);
        publish_action(stream.id_, http3_transport_action::reset_stream, http3_error_code::request_cancelled, http3_transport_action_origin::local);
    }
}

bool http3_connection::impl::publish_received_response_head(stream_state& stream, detail::binary_response_head_decoder& decoder, bool stream_ended) {
    if (stream.received_head_ || !decoder.status().has_value()) {
        return false;
    }
    const auto public_id = static_cast<http_stream_id>(stream.id_);
    // Commit the gate only after its event is queued successfully.
    auto request_continue_gate = stream.request_continue_gate_;
    if (decoder.is_informational()) {
        auto head = decoder.finalize_informational(stream_ended);
        if (!head) {
            return false;
        }
        const auto signal = request_continue_gate.on_informational(decoder.status()->status());
        if (signal.has_value()) {
            progress_.mark_stream(public_id);
        }
        events_.push(http3_event(detail::http_stream_event_access::make<http_stream_informational_head_event>(public_id, std::move(*head), signal)));
        stream.received_informational_head_ = true;
        stream.request_continue_gate_ = request_continue_gate;
        return true;
    }
    auto response = decoder.finalize_final(stream_ended);
    if (!response) {
        return false;
    }
    const auto signal = request_continue_gate.on_final();
    events_.push(http3_event(detail::http_stream_event_access::make<http_stream_response_head_event>(public_id, std::move(response->head_), signal, stream_ended)));
    stream.request_continue_gate_ = request_continue_gate;
    stream.remote_content_ = response->content_;
    stream.received_head_ = true;
    if (decoder.content_semantics() == http_response_content_semantics::connect_tunnel) {
        stream.tunnel_active_ = true;
    }
    progress_.mark_stream(public_id);
    return true;
}

int http3_connection::impl::recv_settings_callback(nghttp3_conn*, const nghttp3_proto_settings* settings, void* user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    self.progress_.mark_wake_all();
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
            self.events_.push(http3_deferred_consume_event(public_stream_id, size));
            return;
        }
        if (self.role_ == http_connection_role::server && stream->is_connect_request() && !stream->tunnel_active_) {
            self.events_.push(http3_deferred_consume_event(public_stream_id, size));
            return;
        }
        if (self.role_ == http_connection_role::client) {
            using result = detail::http_remote_content_accounting_result;
            const auto action = stream->received_head_ ? stream->remote_content_.account(size) : result::invalid_message;
            if (action != result::deliver) {
                if (action != result::discard) {
                    self.reject_received_message(*stream);
                }
                self.events_.push(http3_deferred_consume_event(public_stream_id, size));
                return;
            }
        }
        const auto data_kind = stream->tunnel_active_ ? http_stream_data_kind::tunnel : http_stream_data_kind::message;
        // DATA delivered while reading the QPACK encoder stream comes from
        // nghttp3's buffered request input, which it frees before returning.
        const bool own_payload = self.own_data_events_ || self.input_stream_id_ != stream_id;
        self.events_.push_data(detail::http_stream_event_access::make<http_stream_data_event>(public_stream_id, data_kind, byte_view(reinterpret_cast<const std::byte*>(data), size), own_payload, *self.credit_ledger_));
    });
}

int http3_connection::impl::deferred_consume_callback(nghttp3_conn*, std::int64_t stream_id, std::size_t bytes, void* user_data, void*) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        self.events_.push(http3_deferred_consume_event(static_cast<http_stream_id>(stream_id), bytes));
    });
}

int http3_connection::impl::begin_section(std::int64_t stream_id, stream_state* stream, http3_field_section_kind kind) noexcept {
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
        stream->building_header_size_ = detail::binary_field_section_size(max_field_section_size_);
        stream->decoding_section_ = kind;
        observe_field(*stream, http3_field_observation_phase::begin);
        if (stream->read_aborted_) {
            return;
        }
        if (kind == http3_field_section_kind::trailer) {
            stream->section_.emplace<trailer_section>(inline_trailers_);
        } else {
            auto& decoder = stream->section_.emplace<head_section>(inline_header_).get();
            if (role_ == http_connection_role::server) {
                decoder.emplace<detail::binary_request_head_decoder>(static_cast<http_stream_id>(stream_id), http_protocol_version::http3, stream->early_data_);
            } else {
                decoder.emplace<detail::binary_response_head_decoder>(http_protocol_version::http3, stream->request_method_);
            }
        }
        ++active_header_blocks_;
    });
}

int http3_connection::impl::begin_headers_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept {
    return static_cast<impl*>(user_data)->begin_section(stream_id, static_cast<stream_state*>(stream_user_data), http3_field_section_kind::header);
}

int http3_connection::impl::begin_trailers_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept {
    return static_cast<impl*>(user_data)->begin_section(stream_id, static_cast<stream_state*>(stream_user_data), http3_field_section_kind::trailer);
}

int http3_connection::impl::recv_header_callback(nghttp3_conn*, std::int64_t stream_id, std::int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
    if (stream == nullptr || (!stream->read_aborted_ && !stream->decoding_section_)) {
        self.callback_error_ = std::make_exception_ptr(std::logic_error("nghttp3 header callback without section"));
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    const auto name_view = rcbuf_view(name);
    const auto value_view = rcbuf_view(value);
    self.observe_field(*stream, http3_field_observation_phase::field, name_view, value_view);
    if (!stream->building_header_size_.add(name_view, value_view)) {
        self.connection_error_ = http3_error_code::excessive_load;
        self.progress_.mark_wake_all();
        return NGHTTP3_ERR_CALLBACK_FAILURE;
    }
    // QPACK can still deliver fields for an aborted read. Count and observe
    // them above, but do not buffer or retain invalid/excessive sections.
    if (stream->read_aborted_) {
        return 0;
    }
    return callback_guard(self, [&] {
        auto* trailers = std::get_if<trailer_section>(&stream->section_);
        const bool valid = trailers != nullptr
            ? trailers->get().accept_header(self.role_, name_view, value_view)
            : detail::accept_binary_header(std::get<head_section>(stream->section_).get(), self.role_, name_view, value_view, self.request_target_policy_);
        if (!valid) {
            self.reject_received_message(*stream);
        }
    });
}

void http3_connection::impl::finalize_request_head_section(stream_state& stream, detail::binary_request_head_decoder& decoder, bool stream_ended) {
    if (!decoder.finalize({.stream_ended_ = stream_ended, .enable_connect_protocol_ = enable_connect_protocol_})) {
        reject_received_message(stream);
        return;
    }
    stream.received_head_ = true;
    ++received_stream_progress_;
    stream.request_method_ = decoder.known_method();
    stream.tunnel_active_ = stream.is_connect_request();
    // RFC 9220 uses the extended CONNECT request in place of the HTTP/1
    // key exchange.
    stream.websocket_bootstrap_ = !stream_ended && decoder.head().connect_protocol() == "websocket";
    events_.push(http3_event(std::move(decoder).take_event()));
}

int http3_connection::impl::end_headers_callback(nghttp3_conn*, std::int64_t stream_id, int fin, void* user_data, void* stream_user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        auto* stream = stream_user_data != nullptr ? static_cast<stream_state*>(stream_user_data) : self.find_stream(stream_id);
        if (stream == nullptr || (!stream->read_aborted_ && !stream->decoding_section_)) {
            throw std::logic_error("nghttp3 ended unknown field section");
        }
        if (stream->raw_qpack_rejected_) {
            if (stream->raw_qpack_rejected_field_) {
                self.observe_field(*stream, http3_field_observation_phase::field, stream->raw_qpack_rejected_field_->first, stream->raw_qpack_rejected_field_->second);
                stream->raw_qpack_rejected_field_.reset();
            }
            self.reject_received_message(*stream);
        }
        self.observe_field(*stream, http3_field_observation_phase::end);
        const auto section = std::exchange(stream->decoding_section_, std::nullopt);
        if (stream->read_aborted_) {
            return;
        }
        --self.active_header_blocks_;
        if (section == http3_field_section_kind::trailer) {
            // A failed CONNECT can have a normal response body; the successful
            // tunnel and the CONNECT request itself cannot carry trailers.
            if (!stream->received_head_ || stream->tunnel_active_ || (self.role_ == http_connection_role::server && stream->is_connect_request()) || (self.role_ == http_connection_role::client && !stream->remote_content_.terminal_length_valid())) {
                self.reject_received_message(*stream);
                return;
            }
            ++self.received_stream_progress_;
            return;
        }
        auto& decoder = std::get<head_section>(stream->section_).get();
        if (auto* request = std::get_if<detail::binary_request_head_decoder>(&decoder)) {
            self.finalize_request_head_section(*stream, *request, fin != 0);
        } else if (self.publish_received_response_head(*stream, std::get<detail::binary_response_head_decoder>(decoder), fin != 0)) {
            ++self.received_stream_progress_;
        } else {
            self.reject_received_message(*stream);
        }
        stream->section_.emplace<std::monostate>();
    });
}

int http3_connection::impl::stop_sending_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    if (self.suppress_transport_callbacks_) {
        return 0;
    }
    return callback_guard(self, [&] {
        self.progress_.mark_stream(static_cast<http_stream_id>(stream_id));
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
        self.progress_.mark_stream(static_cast<http_stream_id>(stream_id));
        if (auto* stream = self.find_stream(stream_id); stream != nullptr) {
            self.abort_stream_write(*stream);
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
        if (self.role_ == http_connection_role::client && (!stream->received_head_ || !stream->remote_content_.terminal_length_valid())) {
            self.reject_received_message(*stream);
            return;
        }
        stream->read_finished_ = true;
        ++self.received_stream_progress_;
        if (self.role_ == http_connection_role::server && stream->is_connect_request() && !stream->tunnel_active_) {
            return;
        }
        if (stream->tunnel_active_) {
            self.events_.push(detail::http_stream_event_access::make<http_stream_tunnel_end_event>(static_cast<http_stream_id>(stream_id)));
            return;
        }
        const auto semantics = stream->remote_content_.message_content_semantics();
        if (auto* section = std::get_if<trailer_section>(&stream->section_)) {
            auto& trailers = section->get();
            self.events_.push(http3_event(detail::http_stream_event_access::make<http_stream_message_end_event>(static_cast<http_stream_id>(stream_id), std::move(trailers.fields_), semantics, trailers.budget_)));
            stream->section_.emplace<std::monostate>();
        } else {
            self.events_.push_message_end(static_cast<http_stream_id>(stream_id), semantics);
        }
    });
}

void http3_connection::impl::report_goaway_unprocessed(std::int64_t goaway_id) {
    detail::http_header_descriptor_storage<stream_state*, 64> candidates;
    std::size_t signals = 0;
    streams_.for_each([&](stream_state& stream) {
        if ((stream.id_ & 3) == 0 && stream.id_ >= goaway_id && stream.head_submitted() && !stream.unprocessed_ && !stream.received_any_response_head()) {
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
        report_unprocessed(*stream, {.read_ = stream->read_open_on_transport(), .write_ = stream->write_open_on_transport()});
    }
}

int http3_connection::impl::shutdown_callback(nghttp3_conn*, std::int64_t id, void* user_data) noexcept {
    auto& self = *static_cast<impl*>(user_data);
    return callback_guard(self, [&] {
        const bool client = self.role_ == http_connection_role::client;
        const auto cutoff = static_cast<http_stream_id>(id);
        const bool notice = cutoff == (client ? NGHTTP3_SHUTDOWN_NOTICE_STREAM_ID : NGHTTP3_SHUTDOWN_NOTICE_PUSH_ID);
        self.peer_draining_ = true;
        self.progress_.mark_wake_all();
        self.events_.push(http3_goaway_event(notice ? std::nullopt : std::optional<http_stream_id>(cutoff)));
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
        self.events_.push(http3_event(std::move(*self.building_origins_)));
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
            if (stream != nullptr && stream->rejected_message_) {
                const auto source = stream->abort_source_.value_or(http_stream_close_source::local);
                self.events_.push(detail::http_stream_event_access::make<http_stream_closed_event>(static_cast<http_stream_id>(stream_id), static_cast<std::uint64_t>(http3_error_code::message_error), source));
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
        self.events_.push(detail::http_stream_event_access::make<http_stream_closed_event>(static_cast<http_stream_id>(stream_id), error_code, source));
    });
}

http3_transport_status http3_connection::impl::publish_peer_termination(std::int64_t stream_id, std::optional<http3_error_code> peer_error, http3_transport_action action, open_stream_halves remaining_open) {
    if (!peer_error.has_value()) {
        return http3_transport_status::accepted;
    }
    try {
        auto* stream = find_stream(stream_id);
        if (stream != nullptr && stream->unprocessed_) {
            return http3_transport_status::accepted;
        }
        if (role_ == http_connection_role::client && stream != nullptr && *peer_error == http3_error_code::request_rejected && stream->head_submitted() && !stream->received_any_response_head()) {
            report_unprocessed(*stream, remaining_open);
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
