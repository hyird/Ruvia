// HTTP/2 wire observation and inbound/outbound frame callback dispatch.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <nghttp2/nghttp2.h>

#include "fields/http_advertisement_payload.h"
#include "fields/http_field_text.h"
#include "http2/http2_engine.h"
#include "http2/http2_stream_state.h"
#include "ruvia/byte_view.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"

namespace ruvia {

http2_setting_entry http2_received_settings::at(std::size_t index) const {
    if (index >= size_) {
        throw std::out_of_range("HTTP/2 received SETTINGS index out of range");
    }
    return entries_[index];
}

}  // namespace ruvia

namespace ruvia::detail {

namespace {

[[nodiscard]] std::string_view bytes_view(const std::uint8_t* data, std::size_t size) noexcept {
    return size == 0 ? std::string_view{} : std::string_view(reinterpret_cast<const char*>(data), size);
}

[[nodiscard]] std::uint32_t read_u32(byte_view bytes) noexcept {
    return (std::to_integer<std::uint32_t>(bytes[0]) << 24) | (std::to_integer<std::uint32_t>(bytes[1]) << 16) | (std::to_integer<std::uint32_t>(bytes[2]) << 8) | std::to_integer<std::uint32_t>(bytes[3]);
}

// Frame types that cannot advance a stream, judged from the header alone:
// empty DATA without END_STREAM is charged here because nghttp2 completes a
// zero-length frame only once later input arrives. Padding-only DATA is judged
// once received, a PING ACK by whether it answers our PING, and RST_STREAM by
// the Rapid-Reset budget. The first SETTINGS is the mandatory connection
// preface (RFC 9113 section 3.4).
[[nodiscard]] bool non_progress_frame_header(const nghttp2_frame_hd& header, bool received_peer_settings) noexcept {
    switch (header.type) {
        case NGHTTP2_DATA:
            return header.length == 0 && (header.flags & NGHTTP2_FLAG_END_STREAM) == 0;
        case NGHTTP2_HEADERS:
        case NGHTTP2_PUSH_PROMISE:
        case NGHTTP2_CONTINUATION:
        case NGHTTP2_RST_STREAM:
            return false;
        case NGHTTP2_SETTINGS:
            return (header.flags & NGHTTP2_FLAG_ACK) == 0 && received_peer_settings;
        case NGHTTP2_PING:
            return (header.flags & NGHTTP2_FLAG_ACK) == 0;
        default:
            return true;
    }
}

}  // namespace

void http2_wire_observer::on_begin_frame(const nghttp2_frame_hd& header) noexcept {
    const bool inspect_payload = observes_frames(header.type, header.length);
    if (!inspect_payload && field_observer_ == nullptr) {
        return;
    }
    frame_ = {};
    frame_.observation_sequence_ = next_sequence_++;
    frame_.payload_length_ = static_cast<std::uint32_t>(header.length);
    frame_.stream_id_ = static_cast<std::uint32_t>(header.stream_id);
    frame_.type_ = static_cast<http2_frame_type>(header.type);
    frame_.flags_ = header.flags;
    if (inspect_payload) {
        payload_offset_ = 0;
        scalar_size_ = 0;
        headers_padding_ = header.type == NGHTTP2_HEADERS && (header.flags & NGHTTP2_FLAG_PADDED) != 0;
        if (header.type == NGHTTP2_SETTINGS) {
            frame_.settings_complete_ = header.length % 6 == 0 && header.length / 6 <= frame_.settings_.size();
        }
        observe_inbound_payload_ = header.length != 0;
        if (!observe_inbound_payload_) {
            frame_observer_(context_, frame_);
        }
    }
}

std::span<const http2_setting_entry> http2_wire_observer::on_frame_payload_chunk(std::string_view chunk, bool complete) noexcept {
    if (!observe_inbound_payload_) {
        return {};
    }
    observe_frame_payload(chunk);
    if (!complete) {
        return {};
    }
    observe_inbound_payload_ = false;
    if (frame_observer_) {
        frame_observer_(context_, frame_);
    }
    if (frame_.settings_count_ > 1 && frame_.settings_complete_ && frame_.stream_id_ == 0 && (frame_.flags_ & NGHTTP2_FLAG_ACK) == 0) {
        return frame_.settings();
    }
    return {};
}

void http2_wire_observer::observe_frame_payload(std::string_view input) noexcept {
    const auto type = frame_.type_;
    const bool settings = type == http2_frame_type::settings;
    const bool window = type == http2_frame_type::window_update;
    const bool priority = type == http2_frame_type::priority || (type == http2_frame_type::headers && (frame_.flags_ & NGHTTP2_FLAG_PRIORITY) != 0);
    if (!settings && !window && !priority) {
        return;
    }
    const auto scalar_bytes = settings ? std::size_t{6} : (window ? std::size_t{4} : std::size_t{5});
    for (const unsigned char byte : input) {
        const auto offset = payload_offset_++;
        if (headers_padding_ && offset == 0) {
            continue;
        }
        if (!settings && scalar_size_ == scalar_bytes) {
            break;
        }
        scalar_[scalar_size_++] = byte;
        if (scalar_size_ != scalar_bytes) {
            continue;
        }
        const auto scalar = std::as_bytes(std::span(scalar_));
        if (settings) {
            if (frame_.settings_count_ < frame_.settings_.size()) {
                frame_.settings_[frame_.settings_count_++] = {static_cast<http2_setting_id>((std::uint16_t{scalar_[0]} << 8) | scalar_[1]), read_u32(scalar.subspan(2))};
            }
            scalar_size_ = 0;
        } else if (window) {
            frame_.window_increment_ = read_u32(scalar) & 0x7fffffffU;
        } else {
            const auto dependency = read_u32(scalar);
            frame_.priority_ = http2_received_priority{.stream_id_ = frame_.stream_id_, .stream_dependency_ = dependency & 0x7fffffffU, .weight_ = static_cast<std::uint16_t>(scalar_[4] + 1), .exclusive_ = (dependency & 0x80000000U) != 0};
        }
    }
}

void http2_wire_observer::on_begin_headers(std::uint32_t stream_id, http_field_section section) noexcept {
    if (field_observer_ == nullptr) {
        return;
    }
    header_sequence_ = frame_.observation_sequence_;
    header_stream_ = stream_id;
    header_section_ = section;
    field_index_ = 0;
    emit_field(http_field_observation_phase::begin);
}

void http2_wire_observer::on_header(std::string_view name, std::string_view value) noexcept {
    emit_field(http_field_observation_phase::field, name, value);
}

void http2_wire_observer::on_end_headers() noexcept {
    emit_field(http_field_observation_phase::end);
}

void http2_wire_observer::emit_field(http_field_observation_phase phase, std::string_view name, std::string_view value) noexcept {
    if (field_observer_ == nullptr) {
        return;
    }
    const http2_field_metadata metadata{.first_frame_observation_sequence_ = header_sequence_, .frame_observation_sequence_ = frame_.observation_sequence_, .stream_id_ = header_stream_, .section_ = header_section_, .field_index_ = field_index_, .phase_ = phase, .name_ = name, .value_ = value};
    field_observer_(context_, metadata);
    if (phase == http_field_observation_phase::field) {
        ++field_index_;
    }
}

int http2_engine::on_begin_frame(const nghttp2_frame_hd& header) {
    wire_observer_.on_begin_frame(header);
    if (non_progress_frame_header(header, peer_settings_.has_value())) {
        charge_non_progress_frame();
    }
    switch (header.type) {
        case NGHTTP2_HEADERS:
            if ((header.stream_id & 1) != 0) {
                // A response crossing a client reset still contradicts a lower
                // GOAWAY, even if its field block is discarded (§§5.1, 8.7).
                auto& highest = role_ == http_connection_role::server ? highest_peer_stream_id_ : highest_processed_request_id_;
                highest = (std::max)(highest, static_cast<std::uint32_t>(header.stream_id));
            }
            break;
        case NGHTTP2_PUSH_PROMISE:
            // Even a promise nghttp2 cancels before on_begin_headers (e.g.,
            // while disabling push) rules out replay of its parent (§8.7).
            if (role_ == http_connection_role::client) {
                const auto parent_id = static_cast<std::uint32_t>(header.stream_id);
                highest_processed_request_id_ = (std::max)(highest_processed_request_id_, parent_id);
                if (auto* parent = streams_.find(parent_id)) {
                    parent->mark_request_processed();
                }
            }
            break;
        case NGHTTP2_PRIORITY:
            // nghttp2 skips the deprecated payload, but stream zero is still
            // a connection error (RFC 9113 §6.3).
            if (header.stream_id == 0) {
                fail_connection(http2_error_code::protocol_error);
            }
            break;
        case NGHTTP2_PRIORITY_UPDATE:
            if (role_ != http_connection_role::server || header.stream_id != 0) {
                fail_connection(http2_error_code::protocol_error);
            } else if (header.length < 4) {
                fail_connection(http2_error_code::frame_size_error);
            }
            break;
        case static_cast<std::uint8_t>(http2_frame_type::alternative_service):
        case static_cast<std::uint8_t>(http2_frame_type::origin):
            extension_payload_.clear();
            break;
        default:
            break;
    }
    return 0;
}

int http2_engine::on_extension_chunk(const nghttp2_frame_hd& header, std::string_view data) {
    if (header.type == NGHTTP2_PRIORITY_UPDATE) {
        // The ID is mandatory, so the last chunk always completes this frame.
        // Only fragmented updates need storage beyond the current feed().
        if (data.size() != header.length) {
            extension_payload_.append(data);
            if (extension_payload_.size() != header.length) {
                return 0;
            }
            data = extension_payload_;
        }
        on_priority_update_frame(data);
        http_clear_string_retaining_small(extension_payload_);
    } else if (role_ == http_connection_role::client && (header.type == static_cast<std::uint8_t>(http2_frame_type::alternative_service) || (header.type == static_cast<std::uint8_t>(http2_frame_type::origin) && receive_origin_advertisements_))) {
        extension_payload_.append(data);
    }
    return 0;
}

int http2_engine::on_frame_recv(const nghttp2_frame& frame) {
    if (connection_error_) {
        return 0;
    }
    switch (frame.hd.type) {
        case NGHTTP2_DATA: {
            const bool end_stream = (frame.hd.flags & NGHTTP2_FLAG_END_STREAM) != 0;
            const auto content_bytes = frame.hd.length - frame.data.padlen;
            if (content_bytes == 0 && !end_stream) {
                // nghttp2 skips the chunk callback for empty and padding-only
                // DATA. Even these frames require a final head (RFC 9113 §8.1).
                if (const auto* stream = streams_.find(frame.hd.stream_id); stream != nullptr && !stream->is_aborted() && !stream->message_.received_head()) {
                    reset_stream_for_peer_error(stream->id(), http2_error_code::protocol_error);
                }
                if (frame.hd.length != 0) {
                    charge_non_progress_frame();
                }
                break;
            }
            abuse_budgets_.refund_non_progress_frames(content_bytes);
            if (end_stream) {
                ++received_stream_progress_;
                if (auto* stream = streams_.find(frame.hd.stream_id); stream != nullptr && !stream->is_aborted()) {
                    finish_remote_stream(*stream);
                }
            }
            break;
        }
        case NGHTTP2_HEADERS:
        case NGHTTP2_PUSH_PROMISE:
            finish_header_block();
            break;
        case NGHTTP2_RST_STREAM:
            on_rst_stream_frame(frame);
            break;
        case NGHTTP2_SETTINGS:
            if ((frame.hd.flags & NGHTTP2_FLAG_ACK) == 0) {
                on_settings_frame(frame);
            }
            break;
        case NGHTTP2_PING:
            on_ping_frame(frame);
            break;
        case NGHTTP2_GOAWAY:
            on_goaway_frame(frame);
            break;
        case NGHTTP2_WINDOW_UPDATE:
            if (frame.hd.stream_id == 0) {
                progress_.mark_wake_all();
            } else {
                progress_.mark_stream(static_cast<http_stream_id>(static_cast<std::uint32_t>(frame.hd.stream_id)));
            }
            if (receive_frame_metadata_) {
                events_.push(http2_received_window_update{.stream_id_ = static_cast<std::uint32_t>(frame.hd.stream_id), .increment_ = static_cast<std::uint32_t>(frame.window_update.window_size_increment)});
            }
            break;
        case static_cast<std::uint8_t>(http2_frame_type::alternative_service):
        case static_cast<std::uint8_t>(http2_frame_type::origin):
            if (role_ == http_connection_role::client && (frame.hd.type == static_cast<std::uint8_t>(http2_frame_type::alternative_service) || receive_origin_advertisements_)) {
                on_advertisement_frame(frame.hd);
            }
            break;
        default:
            break;
    }
    return 0;
}

// RFC 9113 §§6.5.2-3: nghttp2 validates the last occurrence of each
// setting. Check only the values it replaces before applying the frame.
std::optional<http2_error_code> http2_engine::overwritten_setting_error(std::span<const http2_setting_entry> settings) noexcept {
    using id = http2_setting_id;
    std::array<const http2_setting_entry*, static_cast<std::size_t>(id::no_rfc7540_priorities) + 1> previous{};
    std::uint32_t peak_window = 0;
    for (const auto& entry : settings) {
        const auto index = static_cast<std::size_t>(entry.id_);
        if (index >= previous.size()) {
            continue;
        }
        const auto* old = std::exchange(previous[index], &entry);
        if (!old) {
            continue;
        }
        const auto value = old->value_;
        switch (entry.id_) {
            case id::initial_window_size:
                if (value > NGHTTP2_MAX_WINDOW_SIZE) {
                    return http2_error_code::flow_control_error;
                }
                peak_window = (std::max)(peak_window, value);
                break;
            case id::max_frame_size:
                if (value < http2_default_max_frame_size || value > http2_max_frame_size) {
                    return http2_error_code::protocol_error;
                }
                break;
            case id::enable_push:
                if (value > 1 || (role_ == http_connection_role::client && value != 0)) {
                    return http2_error_code::protocol_error;
                }
                break;
            case id::enable_connect_protocol:
                // RFC 8441 §3: a server cannot withdraw a previous 1,
                // including one advertised in an earlier SETTINGS frame.
                if (value > 1 || (role_ == http_connection_role::client && ((value == 1 && entry.value_ == 0) || (value == 0 && peer_settings_ && peer_settings_->enable_connect_protocol_)))) {
                    return http2_error_code::protocol_error;
                }
                break;
            case id::no_rfc7540_priorities:
                // RFC 9218 §2.1: the first SETTINGS frame fixes this value.
                if (value > 1 || (peer_settings_ && value != static_cast<std::uint32_t>(peer_settings_->no_rfc7540_priorities_))) {
                    return http2_error_code::protocol_error;
                }
                break;
            default:
                break;
        }
    }
    // Only a transient peak above both endpoints of the change can hide
    // an overflow of an active stream's window (RFC 9113 §6.9.2).
    if (peak_window != 0 && peak_window > previous[static_cast<std::size_t>(id::initial_window_size)]->value_) {
        const auto initial = peer_setting(NGHTTP2_SETTINGS_INITIAL_WINDOW_SIZE);
        if (peak_window > initial) {
            const auto limit = NGHTTP2_MAX_WINDOW_SIZE - static_cast<std::int32_t>(peak_window - initial);
            bool overflow = false;
            streams_.for_each([&](const http2_stream_state& stream) {
                if (!stream.closed() && nghttp2_session_get_stream_remote_window_size(session_.get(), static_cast<std::int32_t>(stream.id())) > limit) {
                    overflow = true;
                }
            });
            if (overflow) {
                return http2_error_code::flow_control_error;
            }
        }
    }
    return std::nullopt;
}

void http2_engine::on_settings_frame(const nghttp2_frame& frame) {
    progress_.mark_wake_all();
    // nghttp2 applied the frame before this callback; later reads cost nothing.
    peer_settings_ = http2_peer_settings{
        // These capabilities are directional (RFC 8441 §3, RFC 9113 §6.5.2).
        .enable_connect_protocol_ = role_ == http_connection_role::client && peer_setting(NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL) == 1,
        .enable_push_ = role_ == http_connection_role::server && peer_setting(NGHTTP2_SETTINGS_ENABLE_PUSH) != 0,
        .no_rfc7540_priorities_ = peer_setting(NGHTTP2_SETTINGS_NO_RFC7540_PRIORITIES) != 0,
        .max_concurrent_streams_ = peer_setting(NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS),
        .max_frame_size_ = peer_setting(NGHTTP2_SETTINGS_MAX_FRAME_SIZE),
        .max_header_list_size_ = peer_setting(NGHTTP2_SETTINGS_MAX_HEADER_LIST_SIZE),
    };
    if (!receive_frame_metadata_) {
        return;
    }
    auto settings = std::make_unique<http2_received_settings>();
    const auto count = (std::min)(frame.settings.niv, http2_received_settings::max_entries);
    for (std::size_t index = 0; index < count; ++index) {
        settings->entries_[index] = http2_setting_entry{.id_ = static_cast<http2_setting_id>(frame.settings.iv[index].settings_id), .value_ = frame.settings.iv[index].value};
    }
    settings->size_ = count;
    events_.push(http2_event(std::move(settings)));
}

void http2_engine::on_ping_frame(const nghttp2_frame& frame) {
    if ((frame.hd.flags & NGHTTP2_FLAG_ACK) == 0) {
        return;
    }
    const auto payload = bytes_view(frame.ping.opaque_data, sizeof(frame.ping.opaque_data));
    // The drain PING's ACK completes the round trip that in-flight stream
    // creation was given (RFC 9113 §6.8).
    if (payload == http2_drain_ping_payload && drain_.awaiting_round_trip()) {
        submit_final_goaway();
    } else if (payload == http2_liveness_ping_payload && liveness_ping_outstanding_) {
        liveness_ping_outstanding_ = false;
    } else {
        // An ACK that answers no outstanding PING of ours.
        charge_non_progress_frame();
    }
}

void http2_engine::charge_non_progress_frame() {
    if (!abuse_budgets_.charge_non_progress_frame()) {
        fail_connection(http2_error_code::enhance_your_calm);
    }
}

void http2_engine::on_goaway_frame(const nghttp2_frame& frame) {
    const http2_goaway_event goaway(static_cast<std::uint32_t>(frame.goaway.last_stream_id), static_cast<http2_error_code>(frame.goaway.error_code));
    // A GOAWAY boundary can cover more live streams than the concurrency budget:
    // reserved push promises hold no concurrency slot (RFC 9113 §5.1.2, §8.4.2)
    // yet remain open and must be closed here.
    http_header_descriptor_storage<std::uint32_t, 512> candidates;
    if (role_ == http_connection_role::client) {
        // A response head or PUSH_PROMISE contradicts a lower GOAWAY
        // boundary even after its request has been retired (RFC 9113 §8.7).
        if (highest_processed_request_id_ > goaway.last_stream_id()) {
            fail_connection(http2_error_code::protocol_error);
            return;
        }
        streams_.for_each([&](http2_stream_state& stream) {
            if ((stream.id() & 1U) != 0 && stream.id() > goaway.last_stream_id() && !stream.is_aborted()) {
                candidates.append(stream.id());
            }
        });
    } else {
        streams_.for_each([&](http2_stream_state& stream) {
            if ((stream.id() & 1U) != 0 || stream.closed()) {
                return;
            }
            if (stream.id() > goaway.last_stream_id()) {
                candidates.append(stream.id());
            } else if (stream.push_reservation() == http2_push_reservation::local && !stream.owner_reset_pending()) {
                // The promise was seen, but GOAWAY forbids opening its
                // response stream (RFC 9113 §§5.1, 6.8, 8.4.2).
                submit_owner_reset(&stream, stream.id(), http2_error_code::cancel);
            }
        });
    }
    auto unprocessed_stream_ids = candidates.mutable_view();
    std::ranges::sort(unprocessed_stream_ids);
    events_.reserve_signals(1 + unprocessed_stream_ids.size());

    // A valid peer GOAWAY is graceful shutdown, not a local connection error. Its
    // sender opens no further streams (RFC 9113 §6.8), so our directional GOAWAY
    // follows at once without a round trip.
    drain_.mark_peer_draining();
    peer_goaway_failed_ = goaway.error() != http2_error_code::no_error;
    submit_final_goaway();
    progress_.mark_wake_all();
    events_.push(goaway);
    for (const auto stream_id : unprocessed_stream_ids) {
        auto* stream = streams_.find(stream_id);
        if (role_ == http_connection_role::server) {
            (void)close_stream(stream, http_stream_close_source::peer_goaway, goaway.received_error());
            continue;
        }
        // Higher locally initiated streams were never processed and can be
        // replayed on a new connection (RFC 9113 §8.7).
        if (close_stream(stream, http_stream_close_source::peer_goaway, goaway.received_error(), close_notification_type::owner_already_knows)) {
            events_.push(http_stream_event_access::make<http_stream_request_unprocessed_event>(stream_id));
        }
    }
}

void http2_engine::on_advertisement_frame(const nghttp2_frame_hd& header) {
    struct payload_guard final {
        std::string& payload_;
        ~payload_guard() {
            http_clear_string_retaining_small(payload_);
        }
    } guard{extension_payload_};
    if (role_ != http_connection_role::client) {
        return;
    }
    const auto payload = as_bytes(extension_payload_);
    if (header.type == static_cast<std::uint8_t>(http2_frame_type::origin)) {
        if (!receive_origin_advertisements_ || header.stream_id != 0 || (header.flags & 0xf) != 0) {
            return;
        }
        auto advertisement = decode_http_origin_advertisement(payload);
        if (advertisement) {
            events_.push(http2_event(std::move(*advertisement)));
        }
        return;
    }
    const auto stream_id = static_cast<std::uint32_t>(header.stream_id);
    const auto* stream = stream_id == 0 ? nullptr : streams_.find(stream_id);
    if (stream_id != 0 && (stream == nullptr || stream->closed() || stream->push_reservation() != http2_push_reservation::none)) {
        return;
    }
    auto advertisement = decode_http2_alternative_service(stream_id, payload);
    if (!advertisement) {
        return;  // Ignore invalid origin associations first (RFC 7838 §4).
    }
    if (stream != nullptr && stream->peer_half_closed()) {
        reset_stream_for_peer_error(stream_id, http2_error_code::stream_closed);
        return;
    }
    if (stream != nullptr && stream->message_.is_connect()) {
        if (stream->message_.tunnel_established()) {
            // RFC 9113 §8.5 permits only DATA and stream management on a tunnel.
            reset_stream_for_peer_error(stream_id, http2_error_code::protocol_error);
        }
        return;
    }
    events_.push(http2_event(std::move(*advertisement)));
}

void http2_engine::apply_priority(std::uint32_t id, http_priority_fields fields) {
    const auto priority = fields.request_priority();
    const nghttp2_extpri native_priority{priority.urgency_.value(), priority.incremental_ ? 1 : 0};
    check_nghttp2(nghttp2_session_change_extpri_stream_priority(session_.get(), static_cast<std::int32_t>(id), &native_priority, 0));
}

void http2_engine::on_priority_update_frame(std::string_view payload) {
    // RFC 9218 §7.1: invalid targets are errors even with unparseable fields.
    const auto id = read_u32(as_bytes(payload)) & 0x7fffffffU;
    const bool push = (id & 1U) == 0;
    if (id == 0 || (push && id >= nghttp2_session_get_next_stream_id(session_.get()))) {
        fail_connection(http2_error_code::protocol_error);
        return;
    }
    const auto parsed = parse_http_priority(payload.substr(4));
    if (!parsed) {
        return;  // A malformed Priority field does not prioritize a stream.
    }
    if (!push && id > highest_peer_stream_id_) {
        // Rejected HEADERS advance the high-water mark without publishing a head.
        discard_idle_priorities_before(highest_peer_stream_id_ + 1U);
        if (!remember_idle_priority(id, *parsed)) {
            return;
        }
    } else {
        // A PRIORITY_UPDATE cannot interrupt a field block (RFC 9113 §4.3).
        // An open stream's snapshot is final; only the event changes priority.
        const auto* stream = streams_.find(id);
        if (stream == nullptr || stream->is_aborted() || stream->message_.send_ended()) {
            return;
        }
        apply_priority(id, *parsed);
    }
    progress_.mark_stream(id);
    events_.push(http_priority_update{id, push, *parsed});
}

void http2_engine::on_rst_stream_frame(const nghttp2_frame& frame) {
    const auto stream_id = static_cast<std::uint32_t>(frame.hd.stream_id);
    const auto error = static_cast<http2_error_code>(frame.rst_stream.error_code);
    auto* stream = streams_.find(stream_id);
    // RFC 9113 §8.7: REFUSED_STREAM on a stream this client opened means the
    // server did no processing; the owner may replay the request. A refusal
    // after a response head or PUSH_PROMISE contradicts that and stays a reset.
    const bool refused_request = role_ == http_connection_role::client && error == http2_error_code::refused_stream && (stream_id & 1U) != 0 && stream != nullptr && !stream->peer_processed_request();
    if (stream != nullptr && !stream->closed()) {
        if (refused_request) {
            if (close_stream(stream, http_stream_close_source::peer, error, close_notification_type::owner_already_knows)) {
                events_.push(http_stream_event_access::make<http_stream_request_unprocessed_event>(stream_id));
            }
        } else {
            (void)close_stream(stream, http_stream_close_source::peer, error);
        }
    } else if (retired_reset_observer_ != nullptr) {
        retired_reset_observer_(retired_reset_context_, stream_id);
    }
    if (!reset_budget_.charge_peer_reset()) {
        fail_connection(http2_error_code::enhance_your_calm);
    }
}

int http2_engine::on_stream_close(std::uint32_t stream_id, std::uint32_t error_code) {
    auto* stream = streams_.find(stream_id);
    // PUSH_PROMISE blocks are decoded without a bound stream.
    if (stream != nullptr && header_block_.has_value() && header_block_->stream_ == stream) {
        header_block_.reset();
    }
    if (stream != nullptr && stream->take_owner_reset_pending() && stream->closed() && stream->window_debt() == 0) {
        streams_.remove(stream_id);
        return 0;
    }
    // After a connection error the owner learns of every stream's end from
    // connection_error(); nghttp2 closing streams while tearing down (for
    // example on the GOAWAY that caused the error) is not a stream event.
    if (stream == nullptr || stream->closed() || connection_error_) {
        return 0;
    }
    // The native close completes a reservation canceled during drain, or
    // reports a stream error that nghttp2 detected itself.
    (void)close_stream(stream, http_stream_close_source::local, static_cast<http2_error_code>(error_code));
    return 0;
}

int http2_engine::before_frame_send(const nghttp2_frame& frame) {
    const bool ack = (frame.hd.flags & NGHTTP2_FLAG_ACK) != 0;
    if ((frame.hd.type == NGHTTP2_PING || frame.hd.type == NGHTTP2_SETTINGS) && ack) {
        if (!abuse_budgets_.charge_outbound_control_ack()) {
            fail_connection(http2_error_code::enhance_your_calm);
            return NGHTTP2_ERR_CANCEL;
        }
        return 0;
    }
    if (frame.hd.type != NGHTTP2_RST_STREAM) {
        return 0;
    }
    const auto stream_id = static_cast<std::uint32_t>(frame.hd.stream_id);
    if (role_ == http_connection_role::client && (stream_id & 1U) == 0) {
        // nghttp2 can cancel an in-flight promise before on_begin_headers.
        // It still reserved the ID and closed lower idle IDs (RFC 9113 §5.1.1).
        highest_peer_stream_id_ = (std::max)(highest_peer_stream_id_, stream_id);
    }
    if (owner_reset_promised_stream_id_ == stream_id) {
        // After a parent reset, nghttp2 cancels the promise again at
        // END_HEADERS. Only our first CANCEL has a live reservation (RFC 9113
        // §5.4.2). Field blocks cannot interleave, and IDs never repeat.
        return nghttp2_session_find_stream(session_.get(), frame.hd.stream_id) == nullptr ? NGHTTP2_ERR_CANCEL : 0;
    }
    if (auto* stream = streams_.find(stream_id); stream != nullptr && stream->take_owner_reset_pending()) {
        if (stream->closed() && stream->window_debt() == 0) {
            streams_.remove(stream_id);
        }
        return 0;
    }
    // Every other RST_STREAM answers a peer frame.
    if (!abuse_budgets_.charge_peer_error_reset()) {
        fail_connection(http2_error_code::enhance_your_calm);
        return NGHTTP2_ERR_CANCEL;
    }
    return 0;
}

int http2_engine::on_frame_send(const nghttp2_frame& frame) {
    if (frame.hd.type == NGHTTP2_DATA || frame.hd.type == NGHTTP2_HEADERS) {
        abuse_budgets_.refund_non_progress_frames(frame.hd.type == NGHTTP2_DATA ? frame.hd.length : 0);
    }
    // A GOAWAY carrying an error is nghttp2's own connection error (or ours,
    // already recorded); graceful drain GOAWAYs carry NO_ERROR.
    if (frame.hd.type == NGHTTP2_GOAWAY && frame.goaway.error_code != NGHTTP2_NO_ERROR) {
        record_failure(static_cast<http2_error_code>(frame.goaway.error_code));
    } else if (frame.hd.type == NGHTTP2_DATA && frame.hd.length == 0 && (frame.hd.flags & NGHTTP2_FLAG_END_STREAM) != 0) {
        // Only a rejected client CONNECT can owe a deferred empty FIN.
        const auto stream_id = static_cast<std::uint32_t>(frame.hd.stream_id);
        if (auto* stream = streams_.find(stream_id); stream != nullptr && stream->take_deferred_fin()) {
            retire_stream_if_complete(*stream);
        }
    }
    return 0;
}

}  // namespace ruvia::detail
