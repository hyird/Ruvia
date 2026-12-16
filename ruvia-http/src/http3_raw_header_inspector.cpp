#include "http3_raw_header_inspector.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>

#include <nghttp3/nghttp3.h>

#include "http_field_kind.h"
#include "http_uri_syntax.h"
#include "ruvia/http_field_syntax.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] std::string_view rcbuf_view(nghttp3_rcbuf* buffer) noexcept {
    const auto value = nghttp3_rcbuf_get_buf(buffer);
    return {reinterpret_cast<const char*>(value.base), value.len};
}

}  // namespace

http3_raw_header_inspector::http3_raw_header_inspector(const http3_raw_header_inspector_config& config, http_c_library_memory& memory, const nghttp3_mem& memory_table) :
    role_(config.role_),
    max_field_section_size_(config.max_field_section_size_),
    memory_(&memory),
    memory_table_(&memory_table),
    frame_observer_(config.frame_observer_),
    observer_context_(config.observer_context_),
    capture_rejected_field_(config.capture_rejected_field_) {
    nghttp3_qpack_decoder* raw_qpack = nullptr;
    const int qpack_result = nghttp3_qpack_decoder_new(&raw_qpack, config.qpack_max_dtable_capacity_, config.qpack_blocked_streams_, memory_table_);
    if (qpack_result != 0) {
        if (qpack_result == NGHTTP3_ERR_NOMEM) {
            memory_->rethrow_allocation_failure();
        }
        memory_->rethrow_if_failed();
        throw std::runtime_error("failed to create nghttp3 QPACK inspector");
    }
    decoder_.reset(raw_qpack);
}

void http3_raw_header_inspector::observe_frame(std::int64_t stream_id, std::uint64_t type, std::uint64_t length) noexcept {
    if (frame_observer_ != nullptr) {
        frame_observer_(observer_context_,
            http3_frame_metadata{
                .observation_sequence_ = frame_observation_sequence_++,
                .stream_id_ = static_cast<http_stream_id>(stream_id),
                .type_ = static_cast<http3_frame_type>(type),
                .payload_length_ = length,
            });
    }
}

void http3_raw_header_inspector::check_raw_qpack_field(bidi_stream_state& stream, std::string_view name, std::string_view value) {
    if (stream.phase_ == section_phase::head && role_ == http_connection_role::client && name == ":status" && value.size() == 3 && value.front() == '1') {
        stream.phase_ = section_phase::head_1xx;
    }
    if (stream.rejected_) {
        return;
    }
    // Catch every RFC 9114 §4.2 / RFC 9110 §5.5 malformed header that nghttp3's
    // internal nghttp3_http_on_header silently strips via NGHTTP3_ERR_REMOVE_HTTP_HEADER.
    const bool malformed_name = name.empty() || (name.front() != ':' && parse_binary_field_name(name) == nullptr);
    const bool malformed_value = !is_valid_http_header_value(value);
    const bool malformed_host = stream.phase_ != section_phase::trailers && role_ == http_connection_role::server && name == "host" && !is_valid_host_header(value);
    if (malformed_name || malformed_value || malformed_host) {
        stream.rejected_ = true;
        if (capture_rejected_field_ && !stream.rejected_field_) {
            stream.rejected_field_.emplace(std::string(name), std::string(value));
        }
    }
}

void http3_raw_header_inspector::inspect_qpack_headers(bidi_stream_state& stream, std::span<const std::byte> bytes, bool frame_ended) {
    if (!decoder_ || stream.read_aborted_) {
        return;
    }
    if (!stream.qpack_sctx_) {
        nghttp3_qpack_stream_context* raw_sctx = nullptr;
        const int rc = nghttp3_qpack_stream_context_new(&raw_sctx, stream.id_, memory_table_);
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
            const auto nread = nghttp3_qpack_decoder_read_request(decoder_.get(), stream.qpack_sctx_.get(), &nv, &flags, data + offset, input.size() - offset, fin ? 1 : 0);
            if (nread < 0) {
                if (nread == NGHTTP3_ERR_NOMEM) {
                    memory_->rethrow_allocation_failure();
                }
                return false;
            }
            offset += static_cast<std::size_t>(nread);
            consumed = offset;
            if ((flags & NGHTTP3_QPACK_DECODE_FLAG_EMIT) != 0) {
                struct rcbuf_guard final {
                    nghttp3_rcbuf* name_;
                    nghttp3_rcbuf* value_;
                    ~rcbuf_guard() {
                        nghttp3_rcbuf_decref(name_);
                        nghttp3_rcbuf_decref(value_);
                    }
                } guard{nv.name, nv.value};
                check_raw_qpack_field(stream, rcbuf_view(nv.name), rcbuf_view(nv.value));
            }
            if ((flags & NGHTTP3_QPACK_DECODE_FLAG_BLOCKED) != 0) {
                return true;
            }
            if ((flags & NGHTTP3_QPACK_DECODE_FLAG_FINAL) != 0) {
                nghttp3_qpack_stream_context_reset(stream.qpack_sctx_.get());
                if (stream.phase_ == section_phase::head) {
                    stream.phase_ = section_phase::trailers;
                } else if (stream.phase_ == section_phase::head_1xx) {
                    stream.phase_ = section_phase::head;
                }
                return false;
            }
            if (nread == 0) {
                break;
            }
        }
        return false;
    };

    const auto max_blocked_bytes = (std::max)(max_field_section_size_, std::uint64_t{65536}) * 2;
    if (stream.blocked_) {
        if (bytes.size() > max_blocked_bytes - stream.blocked_headers_.size()) {
            stream.rejected_ = true;
            return;
        }
        stream.blocked_headers_.append(reinterpret_cast<const char*>(bytes.data()), bytes.size());
        stream.blocked_fin_ = stream.blocked_fin_ || frame_ended;
        return;
    }

    std::size_t consumed = 0;
    const bool blocked = decode_span(bytes, frame_ended, consumed);
    if (blocked) {
        const auto suffix = bytes.subspan(consumed);
        if (suffix.size() > max_blocked_bytes) {
            stream.rejected_ = true;
            return;
        }
        stream.blocked_headers_.assign(reinterpret_cast<const char*>(suffix.data()), suffix.size());
        stream.blocked_ = true;
        stream.blocked_fin_ = frame_ended;
        ++blocked_stream_count_;
    }
}

void http3_raw_header_inspector::drain_blocked_streams() {
    if (blocked_stream_count_ == 0 || !decoder_) {
        return;
    }
    bidi_streams_.for_each([this](bidi_stream_state& stream) {
        if (!stream.blocked_ || stream.read_aborted_) {
            return;
        }
        auto pending = std::move(stream.blocked_headers_);
        stream.blocked_headers_.clear();
        stream.blocked_ = false;
        const bool fin = std::exchange(stream.blocked_fin_, false);
        if (blocked_stream_count_ > 0) {
            --blocked_stream_count_;
        }
        inspect_qpack_headers(stream, std::span<const std::byte>(reinterpret_cast<const std::byte*>(pending.data()), pending.size()), fin);
    });
}

void http3_raw_header_inspector::clear_blocked(bidi_stream_state& stream) noexcept {
    if (std::exchange(stream.blocked_, false) && blocked_stream_count_ > 0) {
        --blocked_stream_count_;
    }
    stream.blocked_fin_ = false;
    stream.blocked_headers_.clear();
}

void http3_raw_header_inspector::inspect_stream(std::int64_t stream_id, std::span<const std::byte> bytes, bool track_bidi_stream, bool read_aborted) {
    if (bytes.empty()) {
        return;
    }
    const auto frame_callback = [this, stream_id](std::uint64_t type, std::uint64_t length) noexcept {
        observe_frame(stream_id, type, length);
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
        scanner->scan(bytes, frame_callback, [this](std::uint64_t type, std::span<const std::byte> payload, bool) {
            if (type == http3_received_frame_scanner::qpack_encoder_payload_type && decoder_ && !payload.empty()) {
                const auto rc = nghttp3_qpack_decoder_read_encoder(decoder_.get(), reinterpret_cast<const std::uint8_t*>(payload.data()), payload.size());
                if (rc == NGHTTP3_ERR_NOMEM) {
                    memory_->rethrow_allocation_failure();
                }
                if (rc >= 0) {
                    drain_blocked_streams();
                }
            }
        });
        return;
    }
    if ((stream_id & 0x3) != 0 || !track_bidi_stream) {
        return;
    }
    auto* stream = bidi_streams_.find(stream_id);
    if (stream == nullptr) {
        stream = bidi_streams_.try_emplace(stream_id, stream_id).first;
    }
    if (read_aborted) {
        stream->read_aborted_ = true;
        clear_blocked(*stream);
    }
    stream->frame_scanner_.scan(bytes, frame_callback, [this, stream](std::uint64_t type, std::span<const std::byte> payload, bool frame_ended) {
        if (type == static_cast<std::uint64_t>(http3_frame_type::headers)) {
            inspect_qpack_headers(*stream, payload, frame_ended);
        } else if (type == static_cast<std::uint64_t>(http3_frame_type::data)) {
            stream->phase_ = section_phase::trailers;
        }
    });
}

void http3_raw_header_inspector::abort_stream_read(std::int64_t stream_id) noexcept {
    if (auto* stream = bidi_streams_.find(stream_id)) {
        stream->read_aborted_ = true;
        clear_blocked(*stream);
    }
}

void http3_raw_header_inspector::erase_unidirectional(std::int64_t stream_id) noexcept {
    (void)uni_scanners_.erase(stream_id);
}

void http3_raw_header_inspector::erase_bidirectional(std::int64_t stream_id) noexcept {
    (void)bidi_streams_.erase_with(stream_id, [this](bidi_stream_state& stream) noexcept {
        clear_blocked(stream);
    });
}

http3_raw_header_inspector::rejection_report http3_raw_header_inspector::consume_rejection(std::int64_t stream_id) noexcept {
    auto* stream = bidi_streams_.find(stream_id);
    if (stream == nullptr || !stream->rejected_) {
        return {};
    }
    return {
        .rejected_ = true,
        .observed_field_ = std::exchange(stream->rejected_field_, std::nullopt),
    };
}

}  // namespace ruvia::detail
