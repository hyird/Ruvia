#include "http3/http3_raw_header_inspector.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <nghttp3/nghttp3.h>

#include "fields/http_advertisement_payload.h"
#include "fields/http_field_kind.h"
#include "multiplexed/http_binary_stream.h"
#include "ruvia/byte_view.h"
#include "ruvia/http_field_syntax.h"
#include "ruvia/http_status.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {

namespace {

// RFC 9218 §7.2: both variants belong exclusively on the client control stream.
[[nodiscard]] constexpr bool is_priority_update(std::uint64_t type) noexcept {
    return type == static_cast<std::uint64_t>(http3_frame_type::priority_update_request) || type == static_cast<std::uint64_t>(http3_frame_type::priority_update_push);
}

// RFC 9114 §§7.2.3–8, 11.2.1 and erratum 7780. Stream placement is
// independent of the header section that may be blocking nghttp3 on QPACK.
[[nodiscard]] constexpr bool forbidden_on_request_stream(std::uint64_t type, http_connection_role receiver) noexcept {
    switch (type) {
        case 0x02:  // Reserved HTTP/2 frame types, not HTTP/3 padding.
        case 0x06:
        case 0x08:
        case 0x09:
        case static_cast<std::uint64_t>(http3_frame_type::cancel_push):
        case static_cast<std::uint64_t>(http3_frame_type::settings):
        case static_cast<std::uint64_t>(http3_frame_type::goaway):
        case static_cast<std::uint64_t>(http3_frame_type::max_push_id):
            return true;
        case static_cast<std::uint64_t>(http3_frame_type::push_promise):
            return receiver == http_connection_role::server;
        default:
            return is_priority_update(type);
    }
}

[[nodiscard]] std::string_view rcbuf_view(nghttp3_rcbuf* buffer) noexcept {
    const auto value = nghttp3_rcbuf_get_buf(buffer);
    return {reinterpret_cast<const char*>(value.base), value.len};
}

}  // namespace

http3_raw_header_inspector::http3_raw_header_inspector(http_connection_role role, const http3_settings& settings, const http3_observers& observers, bool receive_origin_advertisements, http_c_library_memory& memory, const nghttp3_mem& memory_table) noexcept :
    role_(role),
    settings_(settings),
    observers_(observers),
    receive_origin_advertisements_(receive_origin_advertisements),
    memory_(&memory),
    memory_table_(&memory_table) {}

nghttp3_qpack_decoder* http3_raw_header_inspector::ensure_decoder() {
    if (!decoder_) {
        nghttp3_qpack_decoder* raw_qpack = nullptr;
        const int qpack_result = nghttp3_qpack_decoder_new(&raw_qpack, static_cast<std::size_t>(settings_.qpack_max_dtable_capacity_), static_cast<std::size_t>(settings_.qpack_blocked_streams_), memory_table_);
        if (qpack_result != 0) {
            memory_->throw_if_nomem(qpack_result, NGHTTP3_ERR_NOMEM);
            memory_->rethrow_if_failed();
            throw std::runtime_error("failed to create nghttp3 QPACK inspector");
        }
        decoder_.reset(raw_qpack);
    }
    return decoder_.get();
}

void http3_raw_header_inspector::discard_decoder_stream() {
    if (!decoder_) {
        return;
    }
    const auto pending = nghttp3_qpack_decoder_get_decoder_streamlen2(decoder_.get());
    if (pending == 0) {
        return;
    }
    std::array<std::uint8_t, 64> stack_buf{};
    if (pending <= stack_buf.size()) {
        nghttp3_buf dbuf{
            .begin = stack_buf.data(),
            .end = stack_buf.data() + stack_buf.size(),
            .pos = stack_buf.data(),
            .last = stack_buf.data(),
        };
        nghttp3_qpack_decoder_write_decoder(decoder_.get(), &dbuf);
        return;
    }
    std::vector<std::uint8_t> heap_buf(pending);
    nghttp3_buf dbuf{
        .begin = heap_buf.data(),
        .end = heap_buf.data() + heap_buf.size(),
        .pos = heap_buf.data(),
        .last = heap_buf.data(),
    };
    nghttp3_qpack_decoder_write_decoder(decoder_.get(), &dbuf);
}

void http3_raw_header_inspector::observe_frame(std::int64_t stream_id, std::uint64_t type, std::uint64_t length) noexcept {
    if (observers_.frame_observer_ != nullptr) {
        observers_.frame_observer_(observers_.context_,
            http3_frame_metadata{
                .observation_sequence_ = frame_observation_sequence_++,
                .stream_id_ = static_cast<http_stream_id>(stream_id),
                .type_ = static_cast<http3_frame_type>(type),
                .payload_length_ = length,
            });
    }
}

void http3_raw_header_inspector::observe_field(bidi_stream_state& stream, http_field_observation_phase phase, std::string_view name, std::string_view value) const noexcept {
    if (observers_.field_observer_ == nullptr) {
        return;
    }
    http3_field_metadata field{
        .stream_id_ = static_cast<http_stream_id>(stream.id_),
        .section_ = stream.phase_ == section_phase::trailers ? http_field_section::trailer : http_field_section::header,
        .field_index_ = stream.field_count_,
        .phase_ = http_field_observation_phase::begin,
    };
    if (stream.field_count_ == 0) {
        observers_.field_observer_(observers_.context_, field);
    }
    field.phase_ = phase;
    field.name_ = name;
    field.value_ = value;
    observers_.field_observer_(observers_.context_, field);
    stream.field_count_ = phase == http_field_observation_phase::end ? 0 : stream.field_count_ + 1;
}

void http3_raw_header_inspector::check_raw_qpack_field(bidi_stream_state& stream, std::string_view name, rcbuf_owner value_buffer) noexcept {
    const auto value = rcbuf_view(value_buffer.get());
    observe_field(stream, http_field_observation_phase::field, name, value);
    if (!stream.field_size_.add(name, value)) {
        record_protocol_error(NGHTTP3_ERR_H3_EXCESSIVE_LOAD);
        return;
    }
    if (stream.rejected_) {
        return;
    }
    // nghttp3 can discard Host and Content-Length before trailer callbacks.
    // The original section, not just the delivered subset, consumes the budget.
    if (stream.phase_ == section_phase::trailers && !stream.trailer_budget_.add_field(name, value)) {
        stream.rejected_ = true;
        return;
    }
    if (stream.phase_ == section_phase::head) {
        if (role_ == http_connection_role::client && name == ":status") {
            const auto status = http_received_status::try_parse(value);
            if (status && status->status().is_informational()) {
                stream.phase_ = section_phase::head_1xx;
            } else if (stream.connect_ == connect_phase::awaiting_response && status && status->status().is_successful()) {
                stream.connect_ = connect_phase::tunnel;
            }
        } else if (role_ == http_connection_role::client && name == "content-length") {
            // nghttp3 removes this field from a 2xx CONNECT. Only its presence
            // matters for Capsule Protocol, not the value (RFC 9297 §3.2).
            stream.final_response_has_length_ = true;
        } else if (role_ == http_connection_role::server && name == ":method" && value == "CONNECT") {
            stream.phase_ = section_phase::connect_head;
        }
    }
    // CONNECT has no request content (RFC 9110 §9.3.6). nghttp3 can
    // suppress Content-Length entirely, including malformed declarations.
    if (stream.phase_ == section_phase::connect_head && name == "content-length") {
        if (stream.connect_length_ || value.empty() || value.find_first_not_of('0') != std::string_view::npos) {
            stream.rejected_ = true;
        } else {
            stream.connect_length_ = std::move(value_buffer);
        }
        return;
    }
    const bool malformed_name = name.empty() || (name.front() != ':' && parse_binary_field_name(name) == nullptr);
    const bool malformed_value = !is_valid_http_header_value(value);
    const bool malformed_host = stream.phase_ != section_phase::trailers && role_ == http_connection_role::server && name == "host" && !is_valid_host_header(value);
    stream.rejected_ = malformed_name || malformed_value || malformed_host;
}

bool http3_raw_header_inspector::decode_qpack_span(bidi_stream_state& stream, std::span<const std::byte> input, bool fin, std::size_t& consumed) {
    consumed = 0;
    auto* decoder = ensure_decoder();
    if (!stream.qpack_sctx_) {
        nghttp3_qpack_stream_context* raw_sctx = nullptr;
        const int rc = nghttp3_qpack_stream_context_new(&raw_sctx, stream.id_, memory_table_);
        if (rc != 0) {
            memory_->throw_if_nomem(rc, NGHTTP3_ERR_NOMEM);
            memory_->rethrow_if_failed();
            throw std::runtime_error("failed to create nghttp3 QPACK stream context");
        }
        stream.qpack_sctx_.reset(raw_sctx);
    }
    static constexpr std::uint8_t empty_byte = 0;
    const auto* data = input.empty() ? &empty_byte : reinterpret_cast<const std::uint8_t*>(input.data());
    std::size_t offset = 0;
    while (offset < input.size() || fin) {
        nghttp3_qpack_nv nv{};
        std::uint8_t flags = 0;
        const auto nread = nghttp3_qpack_decoder_read_request(decoder, stream.qpack_sctx_.get(), &nv, &flags, data + offset, input.size() - offset, fin ? 1 : 0);
        if (nread < 0) {
            memory_->throw_if_nomem(nread, NGHTTP3_ERR_NOMEM);
            memory_->rethrow_if_failed();
            stream.rejected_ = true;
            // A blocked field section still belongs to its request when
            // encoder instructions resume it (RFC 9204 §§2.2.1, 7.4).
            record_protocol_error(nread == NGHTTP3_ERR_QPACK_HEADER_TOO_LARGE ? NGHTTP3_ERR_QPACK_DECOMPRESSION_FAILED : static_cast<int>(nread));
            return false;
        }
        offset += static_cast<std::size_t>(nread);
        consumed = offset;
        if ((flags & NGHTTP3_QPACK_DECODE_FLAG_EMIT) != 0) {
            const rcbuf_owner name(nv.name);
            check_raw_qpack_field(stream, rcbuf_view(name.get()), rcbuf_owner(nv.value));
            if (protocol_error_ < 0) {
                return false;
            }
        }
        if ((flags & NGHTTP3_QPACK_DECODE_FLAG_BLOCKED) != 0) {
            return true;
        }
        if ((flags & NGHTTP3_QPACK_DECODE_FLAG_FINAL) != 0) {
            observe_field(stream, http_field_observation_phase::end);
            // The scanner can finish several sections before the first HTTP
            // callback. A malformed trailer must not reject a preceding head.
            if (!stream.rejected_) {
                ++stream.accepted_sections_;
            }
            stream.field_size_ = binary_field_section_size(settings_.max_field_section_size_);
            nghttp3_qpack_stream_context_reset(stream.qpack_sctx_.get());
            // The shadow decoder has no outbound QPACK decoder stream; drain its
            // internal Section Ack buffer so long-lived dynamic-table connections
            // never hit NGHTTP3_ERR_QPACK_FATAL on dbuf overflow.
            discard_decoder_stream();
            if (stream.unresolved_response_heads_ != 0) {
                --stream.unresolved_response_heads_;
                // RFC 9114 §4.1: once the status is known to be final, at
                // most one further HEADERS can precede DATA, and if there
                // is one it is trailers, so no DATA can follow it.
                if (stream.phase_ == section_phase::head_1xx) {
                    if (stream.unresolved_response_heads_ == 0 && stream.wire_phase_ != wire_phase::heads) {
                        record_protocol_error(NGHTTP3_ERR_H3_FRAME_UNEXPECTED);
                    }
                } else if (stream.connect_ == connect_phase::tunnel && (stream.unresolved_response_heads_ != 0 || stream.wire_phase_ == wire_phase::trailers || stream.frame_scanner_.deferred_push_length_)) {
                    // QPACK just identified a 2xx CONNECT. Any subsequent
                    // HEADERS or PUSH_PROMISE already on the wire is forbidden (§4.4).
                    record_protocol_error(NGHTTP3_ERR_H3_FRAME_UNEXPECTED);
                } else if (stream.unresolved_response_heads_ != 0) {
                    if (stream.unresolved_response_heads_ > 1 || stream.wire_phase_ != wire_phase::heads) {
                        record_protocol_error(NGHTTP3_ERR_H3_FRAME_UNEXPECTED);
                    }
                    stream.wire_phase_ = wire_phase::trailers;
                    stream.unresolved_response_heads_ = 0;
                } else if (stream.wire_phase_ == wire_phase::heads) {
                    stream.wire_phase_ = wire_phase::content;
                }
            }
            stream.phase_ = stream.phase_ == section_phase::head_1xx ? section_phase::head : section_phase::trailers;
            return false;
        }
        if (nread == 0) {
            break;
        }
    }
    return false;
}

void http3_raw_header_inspector::inspect_qpack_headers(bidi_stream_state& stream, std::span<const std::byte> bytes, bool frame_ended) {
    if (stream.read_aborted_) {
        return;
    }

    if (!stream.blocked_) {
        std::size_t consumed = 0;
        if (!decode_qpack_span(stream, bytes, frame_ended, consumed)) {
            return;
        }
        // RFC 9204 §2.1.2: the prefix alone can exceed the blocked-stream
        // limit. Do not buffer the suffix or let its size mask that error.
        if (blocked_streams_.size() >= settings_.qpack_blocked_streams_) {
            record_protocol_error(NGHTTP3_ERR_QPACK_DECOMPRESSION_FAILED);
            return;
        }
        bytes = bytes.subspan(consumed);
    }

    const auto max_blocked_bytes = (std::max)(settings_.max_field_section_size_, std::uint64_t{65536}) * 2;
    const auto available = max_blocked_bytes - stream.blocked_headers_.size() - stream.blocked_boundaries_.size() * sizeof(std::size_t);
    const auto boundary_bytes = stream.blocked_fin_ ? sizeof(std::size_t) : 0;
    if (boundary_bytes > available || bytes.size() > available - boundary_bytes) {
        // Dropping a suffix would leave nghttp3 blocked on a section the
        // inspector can no longer resume. Stop before buffering it (§10.5).
        record_protocol_error(NGHTTP3_ERR_H3_EXCESSIVE_LOAD);
        return;
    }
    if (!stream.blocked_) {
        blocked_streams_.push_back(static_cast<http_stream_id>(stream.id_));
        stream.blocked_ = true;
    } else if (stream.blocked_fin_) {
        stream.blocked_boundaries_.push_back(stream.blocked_headers_.size());
    }
    stream.blocked_headers_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    stream.blocked_fin_ = frame_ended;
}

void http3_raw_header_inspector::drain_blocked_streams(stream_input& input) {
    if (blocked_streams_.empty() || !decoder_ || protocol_error_ < 0) {
        return;
    }
    const auto insert_count = nghttp3_qpack_decoder_get_icnt(decoder_.get());
    std::size_t write_index = 0;
    for (std::size_t read_index = 0; read_index < blocked_streams_.size(); ++read_index) {
        const auto public_id = blocked_streams_[read_index];
        auto* stream = bidi_streams_.find(static_cast<std::int64_t>(public_id));
        if (stream == nullptr || !stream->blocked_ || stream->read_aborted_) {
            continue;
        }
        // An encoder fragment need not insert anything. In particular, a
        // stream split just after its prefix has no bytes to retry yet.
        if (nghttp3_qpack_stream_context_get_ricnt2(stream->qpack_sctx_.get()) > insert_count) {
            blocked_streams_[write_index++] = public_id;
            continue;
        }
        auto& boundaries = stream->blocked_boundaries_;
        const std::string_view pending(stream->blocked_headers_);
        std::size_t offset = 0;
        for (std::size_t section = 0;; ++section) {
            const bool last = section == boundaries.size();
            const auto end = last ? pending.size() : boundaries[section];
            std::size_t consumed = 0;
            if (decode_qpack_span(*stream, as_bytes(pending.substr(offset, end - offset)), !last || stream->blocked_fin_, consumed)) {
                offset += consumed;
                if (offset != 0) {
                    stream->blocked_headers_.erase(0, offset);
                    boundaries.erase(boundaries.begin(), boundaries.begin() + static_cast<std::ptrdiff_t>(section));
                    for (auto& boundary : boundaries) {
                        boundary -= offset;
                    }
                }
                blocked_streams_[write_index++] = public_id;
                break;
            }
            if (last || protocol_error_ < 0) {
                stream->blocked_ = false;
                stream->blocked_fin_ = false;
                boundaries.clear();
                stream->blocked_headers_.clear();
                if (stream->awaiting_final_headers()) {
                    input.resumed_interims_.push_back(stream->id_);
                }
                break;
            }
            offset = end;
        }
    }
    blocked_streams_.resize(write_index);
}

void http3_raw_header_inspector::clear_blocked(bidi_stream_state& stream) noexcept {
    if (std::exchange(stream.blocked_, false)) {
        std::erase(blocked_streams_, static_cast<http_stream_id>(stream.id_));
    }
    stream.blocked_fin_ = false;
    stream.blocked_boundaries_.clear();
    stream.blocked_headers_.clear();
}

void http3_raw_header_inspector::feed_qpack_encoder(std::span<const std::byte> payload, stream_input& input) {
    if (payload.empty() || protocol_error_ < 0) {
        return;
    }
    // RFC 9204 §§3.2.3, 4.2: the stream itself is always permitted, but
    // even Set Dynamic Table Capacity(0) is an instruction.
    if (settings_.qpack_max_dtable_capacity_ == 0) {
        record_protocol_error(NGHTTP3_ERR_QPACK_ENCODER_STREAM_ERROR);
        return;
    }
    auto* decoder = ensure_decoder();
    const auto rc = nghttp3_qpack_decoder_read_encoder(decoder, reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
    if (rc < 0) {
        memory_->throw_if_nomem(rc, NGHTTP3_ERR_NOMEM);
        memory_->rethrow_if_failed();
        record_protocol_error(rc == NGHTTP3_ERR_QPACK_HEADER_TOO_LARGE ? NGHTTP3_ERR_QPACK_ENCODER_STREAM_ERROR : static_cast<int>(rc));
        return;
    }
    drain_blocked_streams(input);
}

// nghttp3 rejects a zero-length Origin-Entry. RFC 9412 §2.1 permits
// one; RFC 8336 §2.2 discards invalid origins, not the rest of the frame.
void http3_raw_header_inspector::inspect_origin(std::span<const std::byte> bytes, bool ended, stream_input& input) {
    auto& frame = origin_;
    while (!bytes.empty()) {
        if (frame.prefix_bytes_ < 2) {
            frame.length_ = (frame.length_ << 8) | std::to_integer<unsigned>(bytes.front());
            bytes = bytes.subspan(1);
            if (++frame.prefix_bytes_ < 2) {
                // Even a zero low octet must itself fit before the origin
                // text (RFC 9412 §2.1, RFC 9114 §7.1).
                if (bytes.empty() && control_scanner_.remaining_payload() < 1 + (frame.length_ << 8)) {
                    record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
                    return;
                }
                continue;
            }
            // RFC 9412 §2.1: the entry must fit, and any following entry
            // needs at least its two-byte length, even across reads.
            const auto remaining = bytes.size() + control_scanner_.remaining_payload();
            if (frame.length_ > remaining || remaining - frame.length_ == 1) {
                record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
                return;
            }
            if (frame.length_ > settings_.max_field_section_size_ - frame.total_) {
                record_protocol_error(NGHTTP3_ERR_H3_EXCESSIVE_LOAD);
                return;
            }
            frame.total_ += frame.length_;
        }
        const auto count = (std::min)(bytes.size(), frame.length_ - frame.partial_.size());
        const auto text = as_chars(bytes.first(count));
        bytes = bytes.subspan(count);
        if (count == frame.length_) {
            if (is_valid_origin_entry(text)) {
                frame.advertisement_.origins_.emplace_back(text);
            }
        } else {
            frame.partial_.append(text);
            if (frame.partial_.size() != frame.length_) {
                break;
            }
            if (is_valid_origin_entry(frame.partial_)) {
                frame.advertisement_.origins_.push_back(std::move(frame.partial_));
            }
            frame.partial_.clear();
        }
        frame.prefix_bytes_ = 0;
        frame.length_ = 0;
    }
    if (ended) {
        input.origin_.emplace(std::move(frame.advertisement_));
        frame = {};
    }
}

void http3_raw_header_inspector::inspect_settings(std::span<const std::byte> payload, bool ended) noexcept {
    // Only the first frame supplies peer settings. nghttp3 rejects a second
    // frame, which may already be in this same input (RFC 9114 §7.2.4).
    if (settings_phase_ == settings_phase::complete) {
        return;
    }
    while (const auto number = control_integer_.take(payload)) {
        if (settings_phase_ != settings_phase::identifier) {
            // Reject a complete pair before a later parameter can mask
            // its error. A truncated value is still a frame error (§7.1).
            if (settings_phase_ == settings_phase::rejected_value || (settings_phase_ == settings_phase::boolean_value && *number > 1)) {
                record_protocol_error(NGHTTP3_ERR_H3_SETTINGS_ERROR);
                return;
            }
            settings_phase_ = settings_phase::identifier;
            continue;
        }
        const auto bit = setting_bit(*number);
        // RFC 9114 §§7.2.4.1, 11.2.2: reserved IDs are not extensions.
        if (*number == 0 || (*number >= 2 && *number <= 5) || (setting_ids_ & bit) != 0) {
            settings_phase_ = settings_phase::rejected_value;
            continue;
        }
        setting_ids_ |= bit;
        // ENABLE_CONNECT_PROTOCOL and H3_DATAGRAM are Boolean in both
        // directions (RFC 9220 §3, RFC 8441 §3, RFC 9297 §2.1.1).
        settings_phase_ = *number == 0x08 || *number == 0x33 ? settings_phase::boolean_value : settings_phase::value;
    }
    // RFC 9114 §§7.1, 7.2.4: a partial identifier still needs a value;
    // after a value there must be room for a whole pair or no bytes left.
    const auto remaining = control_scanner_.remaining_payload();
    const auto missing = control_integer_.remaining_bytes();
    const bool needs_value = control_integer_.partial() ? settings_phase_ == settings_phase::identifier : settings_phase_ != settings_phase::identifier;
    if (remaining < missing || remaining - missing == (needs_value ? 0U : 1U)) {
        record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
    } else if (ended) {
        settings_phase_ = settings_phase::complete;
    }
}

void http3_raw_header_inspector::inspect_push_id(http3_frame_scanner& scanner, std::span<const std::byte> payload, stream_input& input) noexcept {
    if (const auto error = scanner.push_id_error(payload); error < 0) {
        record_protocol_error(error);
        input.resume_ = scanner.deferred_push_length_;
        input.deferred_bytes_ = 0;
    } else {
        input.deferred_bytes_ += payload.size();
    }
}

void http3_raw_header_inspector::inspect_unidirectional(std::int64_t stream_id, std::span<const std::byte> bytes, stream_input& input) {
    if (stream_id == peer_qpack_decoder_stream_id_) {
        return;
    }
    if (stream_id != peer_control_stream_id_ && stream_id != qpack_encoder_stream_id_) {
        // Only split stream types and ignored streams need a table entry.
        // A completed entry ensures later payload cannot be mistaken for a type.
        auto* pending = uni_scanners_ ? uni_scanners_->find(stream_id) : nullptr;
        if (pending && !pending->type_.partial()) {
            return;
        }
        uni_stream_state initial;
        const auto type = (pending ? *pending : initial).type_.take(bytes);
        if (!type || *type > 3) {
            if (!pending) {
                if (!uni_scanners_) {
                    uni_scanners_ = std::make_unique<uni_scanner_table>();
                }
                (void)uni_scanners_->try_emplace(stream_id, initial);
            }
            return;
        }
        if (pending) {
            (void)uni_scanners_->erase(stream_id);
        }
        if (*type == 1) {
            // RFC 9114 §§4.6, 6.2.2: no MAX_PUSH_ID was ever sent.
            record_protocol_error(role_ == http_connection_role::client ? NGHTTP3_ERR_H3_ID_ERROR : NGHTTP3_ERR_H3_STREAM_CREATION_ERROR);
            return;
        }
        auto& id = *type == 0 ? peer_control_stream_id_ : (*type == 2 ? qpack_encoder_stream_id_ : peer_qpack_decoder_stream_id_);
        if (id) {
            record_protocol_error(NGHTTP3_ERR_H3_STREAM_CREATION_ERROR);
            return;
        }
        id = stream_id;
    }
    if (stream_id == peer_control_stream_id_) {
        const auto frame_callback = [this, stream_id, &input](std::uint64_t type, std::uint64_t length) noexcept {
            observe_frame(stream_id, type, length);
            // Let nghttp3 check the first frame before deferring any push ID
            // or interpreting an extension payload (RFC 9114 §6.2.1).
            if (settings_phase_ != settings_phase::complete) {
                if (type == static_cast<std::uint64_t>(http3_frame_type::settings) && length == 1) {
                    record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
                }
                return;
            }
            const bool cancel = type == static_cast<std::uint64_t>(http3_frame_type::cancel_push);
            if (cancel || type == static_cast<std::uint64_t>(http3_frame_type::goaway) ||
                (role_ == http_connection_role::server && type == static_cast<std::uint64_t>(http3_frame_type::max_push_id))) {
                // Exactly one varint (RFC 9114 §§7.2.3, 7.2.6–7). Reject an
                // impossible width even if no payload has arrived yet.
                if (length != 1 && length != 2 && length != 4 && length != 8) {
                    record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
                } else if (cancel) {
                    input.deferred_bytes_ = 1;
                }
            } else if (type == static_cast<std::uint64_t>(http3_frame_type::origin) && receive_origin_advertisements_ && length == 1) {
                record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
            } else if (is_priority_update(type)) {
                if (role_ == http_connection_role::client) {
                    record_protocol_error(NGHTTP3_ERR_H3_FRAME_UNEXPECTED);
                } else if (type == static_cast<std::uint64_t>(http3_frame_type::priority_update_request)) {
                    priority_id_pending_ = true;
                } else if (length == 0) {
                    record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
                } else {
                    input.deferred_bytes_ = 1;
                }
            }
        };
        std::size_t rejected_bytes = 0;
        input.trailing_bytes_ = control_scanner_.scan(bytes, frame_callback, [this, &input, &rejected_bytes](std::uint64_t type, std::span<const std::byte> payload, bool ended) {
            const auto size = payload.size();
            if (type == static_cast<std::uint64_t>(http3_frame_type::settings)) {
                inspect_settings(payload, ended);
            } else if (settings_phase_ != settings_phase::complete) {
                return false;
            } else if (type == static_cast<std::uint64_t>(http3_frame_type::goaway) ||
                (role_ == http_connection_role::server && type == static_cast<std::uint64_t>(http3_frame_type::max_push_id))) {
                // RFC 9114 §§7.1, 7.2.6–7: exactly one varint. nghttp3
                // otherwise dispatches GOAWAY and parses extra bytes as frames.
                const auto id = control_integer_.take(payload);
                // The first octet fixes the width even across reads. An
                // incomplete ID must consume exactly the remaining frame.
                if (!id && control_integer_.remaining_bytes() == control_scanner_.remaining_payload()) {
                    return true;
                }
                if (!id || !ended || !payload.empty()) {
                    record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
                } else if (type == static_cast<std::uint64_t>(http3_frame_type::max_push_id)) {
                    if (*id < max_push_id_) {
                        record_protocol_error(NGHTTP3_ERR_H3_ID_ERROR);
                    } else {
                        max_push_id_ = *id;
                    }
                }
            } else if (priority_id_pending_) {
                // Validate the element even if nghttp3 skips a long Priority Field Value.
                if (const auto id = control_integer_.take(payload)) {
                    priority_id_pending_ = false;
                    if ((*id & 3U) != 0 || *id / 4 >= client_stream_limit_) {
                        record_protocol_error(NGHTTP3_ERR_H3_ID_ERROR);
                    }
                } else if (ended || control_integer_.remaining_bytes() > control_scanner_.remaining_payload()) {
                    record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
                }
            } else if (type == static_cast<std::uint64_t>(http3_frame_type::origin) && receive_origin_advertisements_) {
                inspect_origin(payload, ended, input);
            } else if (!payload.empty() && (input.deferred_bytes_ != 0 || control_scanner_.deferred_push_length_)) {
                inspect_push_id(control_scanner_, payload, input);
            }
            if (protocol_error_ < 0) {
                // Deliver preceding frames, but never dispatch this ID or a
                // later frame even if nghttp3 would skip the priority value.
                rejected_bytes = size;
                return false;
            }
            // Let nghttp3 validate and dispatch this frame before inspecting
            // the next. A later ID or size error must not mask an earlier
            // control-stream violation merely because both shared a read.
            return !ended;
        });
        input.trailing_bytes_ += rejected_bytes;
        if (input.deferred_bytes_ != 0 && !control_scanner_.deferred_push_length_) {
            control_scanner_.deferred_push_length_ = bytes[bytes.size() - input.deferred_bytes_];
        }
    } else if (stream_id == qpack_encoder_stream_id_) {
        feed_qpack_encoder(bytes, input);
    }
}

bool http3_raw_header_inspector::unidirectional_finished(std::int64_t stream_id) const noexcept {
    const auto* stream = uni_scanners_ ? uni_scanners_->find(stream_id) : nullptr;
    return stream && stream->finished_;
}

bool http3_raw_header_inspector::finish_before_stream_type(std::int64_t stream_id) {
    if (stream_id == peer_control_stream_id_ || stream_id == qpack_encoder_stream_id_ || stream_id == peer_qpack_decoder_stream_id_) {
        return false;
    }
    // Keep the final size fixed until QUIC retires the stream. An empty
    // stream has no scanner yet; an ignored type has already been decoded.
    if (!uni_scanners_) {
        uni_scanners_ = std::make_unique<uni_scanner_table>();
    }
    const auto [stream, inserted] = uni_scanners_->try_emplace(stream_id);
    stream->finished_ = true;
    return inserted || stream->type_.partial();
}

bool http3_raw_header_inspector::fin_before_final_headers(std::int64_t stream_id) const noexcept {
    if ((stream_id & 3) != 0) {
        return false;
    }
    const auto* stream = bidi_streams_.find(stream_id);
    // Complete HEADERS can still be waiting for QPACK instructions. A
    // truncated frame, on the other hand, is a connection error (§7.1).
    return !stream || stream->awaiting_final_headers();
}

int http3_raw_header_inspector::inspect_fin(std::int64_t stream_id) const noexcept {
    if ((stream_id & 2) != 0) {
        // Includes FIN on the last byte of the type (RFC 9114 §6.2.1, RFC 9204 §4.2).
        if (stream_id == peer_control_stream_id_ || stream_id == qpack_encoder_stream_id_ || stream_id == peer_qpack_decoder_stream_id_) {
            return NGHTTP3_ERR_H3_CLOSED_CRITICAL_STREAM;
        }
    } else if (const auto* stream = bidi_streams_.find(stream_id); stream && !stream->read_aborted_ && stream->frame_scanner_.partial_frame()) {
        return NGHTTP3_ERR_H3_FRAME_ERROR;
    }
    return 0;
}

int http3_raw_header_inspector::inspect_stream(std::int64_t stream_id, std::span<const std::byte> bytes, const binary_stream_state* message, bool awaiting_response, stream_input& input) {
    if (bytes.empty()) {
        return protocol_error_;
    }
    const bool unidirectional = (stream_id & 0x2) != 0;
    if (unidirectional) {
        inspect_unidirectional(stream_id, bytes, input);
        return protocol_error_;
    }
    if ((stream_id & 0x3) != 0 || (role_ == http_connection_role::client && !message)) {
        return protocol_error_;
    }
    const bool read_aborted = message && message->read_aborted();
    auto* stream = bidi_streams_.find(stream_id);
    // A response can cross STOP_SENDING (RFC 9000 §3.5). Keep scanning
    // frame boundaries until we see its type, without resuming QPACK.
    if (!awaiting_response && observers_.frame_observer_ == nullptr && (read_aborted || (stream != nullptr && stream->read_aborted_))) {
        if (stream != nullptr) {
            stream->read_aborted_ = true;
            clear_blocked(*stream);
        }
        return protocol_error_;
    }
    if (stream == nullptr) {
        stream = bidi_streams_.try_emplace(stream_id, stream_id, settings_.max_field_section_size_).first;
        if (role_ == http_connection_role::client && message->is_connect()) {
            stream->connect_ = connect_phase::awaiting_response;
        }
    }
    if (message && message->tunnel_established()) {
        stream->connect_ = connect_phase::tunnel;
    }
    if (read_aborted) {
        stream->read_aborted_ = true;
        clear_blocked(*stream);
    }
    const bool accepts_promise = !stream->read_aborted_ && role_ == http_connection_role::client;
    const auto frame_callback = [this, stream, &input](std::uint64_t type, std::uint64_t length) noexcept {
        observe_frame(stream->id_, type, length);
        const bool headers = type == static_cast<std::uint64_t>(http3_frame_type::headers);
        input.saw_headers_ |= headers;
        if (stream->read_aborted_) {
            return;
        }
        const bool data = type == static_cast<std::uint64_t>(http3_frame_type::data);
        // RFC 9114 §4.1: DATA needs a final head. Only a pending QPACK
        // section can still supply one before this DATA frame.
        const bool premature_data = data && stream->wire_phase_ == wire_phase::heads && stream->unresolved_response_heads_ == 0;
        // RFC 9114 §4.4: reject the frame before decoding fields or waiting
        // for a push ID, even when the 2xx and the next frame share a read.
        const bool promise = type == static_cast<std::uint64_t>(http3_frame_type::push_promise);
        const bool forbidden_on_tunnel = (headers || promise) && stream->connect_ == connect_phase::tunnel;
        if (premature_data || forbidden_on_request_stream(type, role_) || forbidden_on_tunnel || ((headers || data) && stream->wire_phase_ == wire_phase::trailers)) {
            record_protocol_error(NGHTTP3_ERR_H3_FRAME_UNEXPECTED);
        } else if (headers && length < 2) {
            // Every section needs both Required Insert Count and Delta Base
            // (RFC 9204 §4.5.1), even behind a blocked section.
            record_protocol_error(NGHTTP3_ERR_QPACK_DECOMPRESSION_FAILED);
        } else if (headers && stream->wire_phase_ == wire_phase::content) {
            stream->wire_phase_ = wire_phase::trailers;
        } else if (data || (headers && role_ == http_connection_role::server)) {
            // RFC 9114 §4.1: requests have no interim heads. For responses,
            // DATA also rules out further interim or final heads.
            stream->wire_phase_ = wire_phase::content;
        } else if (headers) {
            ++stream->unresolved_response_heads_;
        } else if (promise) {
            if (length == 0) {
                record_protocol_error(NGHTTP3_ERR_H3_FRAME_ERROR);
            } else {
                input.deferred_bytes_ = 1;
            }
        }
    };
    input.trailing_bytes_ = stream->frame_scanner_.scan(bytes, frame_callback, [this, stream, accepts_promise, &input](std::uint64_t type, std::span<const std::byte> payload, bool frame_ended) {
        if (protocol_error_ < 0) {
            return false;
        }
        if (type == static_cast<std::uint64_t>(http3_frame_type::headers)) {
            inspect_qpack_headers(*stream, payload, frame_ended);
        } else if (type == static_cast<std::uint64_t>(http3_frame_type::data) && !stream->blocked_) {
            stream->phase_ = section_phase::trailers;
        } else if (accepts_promise && type == static_cast<std::uint64_t>(http3_frame_type::push_promise) && !payload.empty()) {
            inspect_push_id(stream->frame_scanner_, payload, input);
            return false;
        }
        return protocol_error_ == 0;
    });
    input.saw_headers_ |= stream->frame_scanner_.receiving_headers();
    if (input.deferred_bytes_ != 0 && !stream->frame_scanner_.deferred_push_length_) {
        stream->frame_scanner_.deferred_push_length_ = bytes[bytes.size() - input.deferred_bytes_];
    }
    return protocol_error_;
}

bool http3_raw_header_inspector::receiving_headers(std::int64_t stream_id) const noexcept {
    const auto* stream = bidi_streams_.find(stream_id);
    // QPACK can be blocked even after the whole frame arrived.
    return stream && !stream->read_aborted_ && (stream->blocked_ || stream->frame_scanner_.receiving_headers());
}

bool http3_raw_header_inspector::qpack_blocked(std::int64_t stream_id) const noexcept {
    const auto* stream = bidi_streams_.find(stream_id);
    return stream && stream->blocked_;
}

void http3_raw_header_inspector::abort_stream_read(std::int64_t stream_id) noexcept {
    if (auto* stream = bidi_streams_.find(stream_id)) {
        stream->read_aborted_ = true;
        stream->connect_length_.reset();
        clear_blocked(*stream);
    }
}

void http3_raw_header_inspector::erase_unidirectional(std::int64_t stream_id) noexcept {
    if (peer_control_stream_id_ == stream_id) {
        peer_control_stream_id_.reset();
    }
    if (qpack_encoder_stream_id_ == stream_id) {
        qpack_encoder_stream_id_.reset();
    }
    if (peer_qpack_decoder_stream_id_ == stream_id) {
        peer_qpack_decoder_stream_id_.reset();
    }
    if (uni_scanners_) {
        (void)uni_scanners_->erase(stream_id);
    }
}

void http3_raw_header_inspector::erase_bidirectional(std::int64_t stream_id) noexcept {
    (void)bidi_streams_.erase_with(stream_id, [this](bidi_stream_state& stream) noexcept {
        clear_blocked(stream);
    });
}

http3_raw_header_inspector::section_report http3_raw_header_inspector::take_section(std::int64_t stream_id) noexcept {
    auto* stream = bidi_streams_.find(stream_id);
    if (stream == nullptr) {
        return {};
    }
    const bool rejected = stream->accepted_sections_ == 0 && stream->rejected_;
    if (stream->accepted_sections_ != 0) {
        --stream->accepted_sections_;
    }
    return {.rejected_ = rejected, .final_response_has_length_ = stream->final_response_has_length_, .connect_length_ = std::move(stream->connect_length_), .trailer_budget_ = stream->trailer_budget_};
}

}  // namespace ruvia::detail
