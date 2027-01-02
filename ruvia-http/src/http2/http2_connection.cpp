// HTTP/2 sans-I/O connection core: session lifecycle, nghttp2 callback
// trampoline, wire ingress, session output flush, and event delivery.
//
// A pure protocol state machine: it never touches a socket, a coroutine, a timer,
// or asio. nghttp2 is a C library: exceptions never cross its frames. A callback
// that throws records the exception and fails the nghttp2 call; the connection
// is then failed and the exception rethrown once nghttp2 has returned.

#include "ruvia/http2_connection.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <nghttp2/nghttp2.h>

#include "fields/http_advertisement_payload.h"
#include "http2/http2_engine.h"
#include "http2/http2_stream_state.h"
#include "multiplexed/http_c_library_memory.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/detail/http2_wire.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_protocol.h"
#include "uri/http_uri_syntax.h"

namespace ruvia::detail {

namespace {

[[nodiscard]] std::string_view bytes_view(const std::uint8_t* data, std::size_t size) noexcept {
    return size == 0 ? std::string_view{} : std::string_view(reinterpret_cast<const char*>(data), size);
}

}  // namespace

// Static entry points registered with nghttp2. Each one is noexcept: an
// exception is recorded on the connection and reported to nghttp2 as a fatal
// callback failure, then rethrown after nghttp2 returns.
struct http2_session_callbacks final {
    template <typename function_type>
    static int guard(void* user_data, function_type&& function) noexcept {
        auto& connection = *static_cast<http2_engine*>(user_data);
        return connection.callback_failure_.guard(NGHTTP2_ERR_CALLBACK_FAILURE, [&] {
            return std::forward<function_type>(function)(connection);
        });
    }

    static int on_begin_frame(nghttp2_session*, const nghttp2_frame_hd* header, void* user_data) noexcept {
        return guard(user_data, [header](http2_engine& connection) {
            return connection.on_begin_frame(*header);
        });
    }
    static int on_begin_headers(nghttp2_session*, const nghttp2_frame* frame, void* user_data) noexcept {
        return guard(user_data, [frame](http2_engine& connection) {
            return connection.on_begin_headers(*frame);
        });
    }
    static int on_header(nghttp2_session*, const nghttp2_frame* frame, nghttp2_rcbuf* name, nghttp2_rcbuf* value, std::uint8_t, void* user_data) noexcept {
        return guard(user_data, [frame, name, value](http2_engine& connection) {
            const auto name_buffer = nghttp2_rcbuf_get_buf(name);
            const auto value_buffer = nghttp2_rcbuf_get_buf(value);
            return connection.on_header(*frame, bytes_view(name_buffer.base, name_buffer.len), bytes_view(value_buffer.base, value_buffer.len));
        });
    }
    static int on_frame_recv(nghttp2_session*, const nghttp2_frame* frame, void* user_data) noexcept {
        return guard(user_data, [frame](http2_engine& connection) {
            return connection.on_frame_recv(*frame);
        });
    }
    static int on_data_chunk_recv(nghttp2_session*, std::uint8_t flags, std::int32_t stream_id, const std::uint8_t* data, std::size_t length, void* user_data) noexcept {
        return guard(user_data, [=](http2_engine& connection) {
            return connection.on_data_chunk_recv(flags, static_cast<std::uint32_t>(stream_id), bytes_view(data, length));
        });
    }
    static int on_stream_close(nghttp2_session*, std::int32_t stream_id, std::uint32_t error_code, void* user_data) noexcept {
        return guard(user_data, [=](http2_engine& connection) {
            return connection.on_stream_close(static_cast<std::uint32_t>(stream_id), error_code);
        });
    }
    static int before_frame_send(nghttp2_session*, const nghttp2_frame* frame, void* user_data) noexcept {
        return guard(user_data, [frame](http2_engine& connection) {
            return connection.before_frame_send(*frame);
        });
    }
    static int on_frame_send(nghttp2_session*, const nghttp2_frame* frame, void* user_data) noexcept {
        return guard(user_data, [frame](http2_engine& connection) {
            return connection.on_frame_send(*frame);
        });
    }
    // NO_COPY DATA (see read_outbound_data): the frame is complete in output_
    // on return, so nghttp2 keeps draining within the same mem_send2 call.
    static int send_data(nghttp2_session*, nghttp2_frame* frame, const std::uint8_t* header, std::size_t length, nghttp2_data_source* source, void* user_data) noexcept {
        return guard(user_data, [=](http2_engine& connection) {
            return connection.append_data_frame(*frame, bytes_view(header, http2_frame_header_bytes), length, *source);
        });
    }
    static int on_extension_chunk(nghttp2_session*, const nghttp2_frame_hd* header, const std::uint8_t* data, std::size_t length, void* user_data) noexcept {
        return guard(user_data, [=](http2_engine& connection) {
            return connection.on_extension_chunk(*header, bytes_view(data, length));
        });
    }
    // Extension payloads are decoded by the engine, not by nghttp2.
    static int unpack_extension(nghttp2_session*, void** payload, const nghttp2_frame_hd*, void*) noexcept {
        *payload = nullptr;
        return 0;
    }
    static nghttp2_ssize pack_extension(nghttp2_session*, std::uint8_t* buffer, std::size_t length, const nghttp2_frame* frame, void*) noexcept {
        const auto& payload = *static_cast<const http2_extension_payload*>(frame->ext.payload);
        if (payload.size_ > length) {
            return NGHTTP2_ERR_CANCEL;
        }
        const auto output = as_mutable_bytes(std::span(buffer, payload.size_));
        switch (static_cast<http2_frame_type>(frame->hd.type)) {
            case http2_frame_type::origin:
                write_http_origin_payload(output, payload.origins_);
                break;
            case http2_frame_type::alternative_service:
                http2_write_alternative_service_payload(output, payload.origin_, payload.field_value_);
                break;
            default:
                return NGHTTP2_ERR_CANCEL;
        }
        return static_cast<nghttp2_ssize>(payload.size_);
    }
    // DATA frames may use the peer's whole SETTINGS_MAX_FRAME_SIZE (RFC 9113
    // §4.2) instead of nghttp2's 16 KiB default.
    static nghttp2_ssize read_length(nghttp2_session*, std::uint8_t, std::int32_t, std::int32_t session_window, std::int32_t stream_window, std::uint32_t remote_max_frame_size, void*) noexcept {
        const auto window = (std::min)(session_window, stream_window);
        return static_cast<nghttp2_ssize>((std::max)(std::int64_t{1}, (std::min)(static_cast<std::int64_t>(remote_max_frame_size), static_cast<std::int64_t>(window))));
    }
};

nghttp2_ssize http2_engine::read_outbound_data(nghttp2_session*, std::int32_t, std::uint8_t*, std::size_t length, std::uint32_t* data_flags, nghttp2_data_source* source, void*) noexcept {
    const auto* data = static_cast<const outbound_data_type*>(source->ptr);
    if (data != nullptr && !data->borrowed_) {
        // The failed drain ended its borrow; this session cannot continue.
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    // The payload stays in the source until append_data_frame has copied it,
    // so a frame nghttp2 drops before sending consumes nothing.
    *data_flags |= NGHTTP2_DATA_FLAG_NO_COPY;
    const auto available = data != nullptr ? data->bytes_.size() : 0;
    const auto payload = (std::min)(length, available);
    if (payload == available) {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    }
    return static_cast<nghttp2_ssize>(payload);
}

int http2_engine::append_data_frame(const nghttp2_frame& frame, std::string_view header, std::size_t payload_bytes, const nghttp2_data_source& source) {
    // RFC 9113 §6.1: nghttp2's padlen counts the Pad Length octet plus at most
    // 255 octets of zero padding.
    static constexpr std::size_t max_padding = 256;
    auto* data = static_cast<outbound_data_type*>(source.ptr);
    if (data != nullptr && !data->borrowed_) {
        // The drain that sized this frame failed and its borrow has ended.
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    const auto bytes = data != nullptr ? data->bytes_ : std::string_view{};
    const auto padding = frame.data.padlen;
    if (payload_bytes > bytes.size() || padding > max_padding) {
        throw std::logic_error("nghttp2 DATA frame does not match its source");
    }
    output_.append_segment(header, {.stream_id_ = static_cast<std::uint32_t>(frame.hd.stream_id), .bytes_ = bytes.substr(0, payload_bytes), .padding_ = padding});
    if (data != nullptr) {
        data->bytes_.remove_prefix(payload_bytes);
        data->finished_ = data->bytes_.empty();
    }
    return 0;
}

http2_engine::http2_engine(const http2_engine_options& options) :
    memory_(options.memory_),
    memory_table_(make_c_library_mem_table<nghttp2_mem>(memory_)),
    streams_(options.settings_.max_concurrent_streams_),
    local_settings_(options.settings_),
    pending_local_max_concurrent_streams_(options.settings_.max_concurrent_streams_),
    role_(options.role_),
    enable_connect_protocol_(options.enable_connect_protocol_),
    enable_push_(options.enable_push_),
    receive_origin_advertisements_(options.receive_origin_advertisements_),
    receive_frame_metadata_(options.receive_frame_metadata_),
    inbound_preface_remaining_(role_ == http_connection_role::server ? http2_client_preface.size() : 0),
    wire_observer_(options.observers_),
    abuse_budgets_(local_settings_.max_non_progress_frames_),
    credit_target_(http_received_data_target::create(return_credit, this)) {
    create_session();
    std::array<nghttp2_settings_entry, 8> entries{};
    const auto entry_count = http2_local_settings_entries(role_, enable_push_, enable_connect_protocol_, local_settings_, entries);
    check_nghttp2(nghttp2_submit_settings(session_.get(), NGHTTP2_FLAG_NONE, entries.data(), entry_count));
    check_nghttp2(nghttp2_session_set_local_window_size(session_.get(), NGHTTP2_FLAG_NONE, 0, static_cast<std::int32_t>((std::max)(local_settings_.initial_window_size_, std::uint32_t{65535}))));
    flush_session();
}

http2_engine::~http2_engine() {
    // Escaped DATA credits must detach before engine state is destroyed.
    credit_target_.reset();
}

void http2_engine::create_session() {
    struct callbacks_deleter final {
        void operator()(nghttp2_session_callbacks* value) const noexcept {
            nghttp2_session_callbacks_del(value);
        }
    };
    struct option_deleter final {
        void operator()(nghttp2_option* value) const noexcept {
            nghttp2_option_del(value);
        }
    };
    nghttp2_session_callbacks* raw_callbacks = nullptr;
    if (nghttp2_session_callbacks_new(&raw_callbacks) != 0) {
        throw std::bad_alloc();
    }
    const std::unique_ptr<nghttp2_session_callbacks, callbacks_deleter> callbacks(raw_callbacks);
    nghttp2_session_callbacks_set_on_begin_frame_callback(callbacks.get(), &http2_session_callbacks::on_begin_frame);
    nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks.get(), &http2_session_callbacks::on_begin_headers);
    nghttp2_session_callbacks_set_on_header_callback2(callbacks.get(), &http2_session_callbacks::on_header);
    nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks.get(), &http2_session_callbacks::on_frame_recv);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks.get(), &http2_session_callbacks::on_data_chunk_recv);
    nghttp2_session_callbacks_set_on_stream_close_callback(callbacks.get(), &http2_session_callbacks::on_stream_close);
    nghttp2_session_callbacks_set_before_frame_send_callback(callbacks.get(), &http2_session_callbacks::before_frame_send);
    nghttp2_session_callbacks_set_on_frame_send_callback(callbacks.get(), &http2_session_callbacks::on_frame_send);
    nghttp2_session_callbacks_set_send_data_callback(callbacks.get(), &http2_session_callbacks::send_data);
    nghttp2_session_callbacks_set_on_extension_chunk_recv_callback(callbacks.get(), &http2_session_callbacks::on_extension_chunk);
    nghttp2_session_callbacks_set_unpack_extension_callback(callbacks.get(), &http2_session_callbacks::unpack_extension);
    nghttp2_session_callbacks_set_pack_extension_callback2(callbacks.get(), &http2_session_callbacks::pack_extension);
    nghttp2_session_callbacks_set_data_source_read_length_callback2(callbacks.get(), &http2_session_callbacks::read_length);

    nghttp2_option* raw_option = nullptr;
    if (nghttp2_option_new(&raw_option) != 0) {
        throw std::bad_alloc();
    }
    const std::unique_ptr<nghttp2_option, option_deleter> option(raw_option);
    // Received DATA is credited only when the owner consumes it.
    nghttp2_option_set_no_auto_window_update(option.get(), 1);
    // Ruvia's request/response validators own HTTP message semantics.
    nghttp2_option_set_no_http_messaging(option.get(), 1);
    // RFC 9113 §6.5.2: no concurrency limit applies until the peer sets one.
    nghttp2_option_set_peer_max_concurrent_streams(option.get(), (std::numeric_limits<std::uint32_t>::max)());
    nghttp2_option_set_max_reserved_remote_streams(option.get(), static_cast<std::uint32_t>(streams_.max_push_streams()));
    nghttp2_option_set_max_send_header_block_length(option.get(), std::size_t{4} * (std::max)(max_http_header_bytes, std::size_t{local_settings_.max_header_list_size_}));
    // Keep connection-local compression bounded even if the peer permits more.
    nghttp2_option_set_max_deflate_dynamic_table_size(option.get(), 4096);
    nghttp2_option_set_max_settings(option.get(), http2_received_settings::max_frame_entries);
    nghttp2_option_set_max_continuations(option.get(), http2_abuse_budgets::max_continuation_frames);
    nghttp2_option_set_max_outbound_ack(option.get(), http2_abuse_budgets::max_undrained_control_frames);
    // The core has no clock: nghttp2's time-based limiters stay out of reach and
    // the deterministic budgets in this class bound abuse instead.
    constexpr auto unlimited = (std::numeric_limits<std::uint64_t>::max)();
    nghttp2_option_set_stream_reset_rate_limit(option.get(), unlimited, 0);
    nghttp2_option_set_glitch_rate_limit(option.get(), unlimited, 0);
    // The native PRIORITY_UPDATE decoder skips payloads larger than its
    // scratch buffer, including mandatory stream ID checks (RFC 9218 §7.1).
    // Route every extension through the framing callbacks for wire observation
    // and accounting. Unknown types remain semantically ignored (RFC 9113 §5.5).
    for (unsigned type = 0x0a; type <= 0xff; ++type) {
        nghttp2_option_set_user_recv_extension_type(option.get(), static_cast<std::uint8_t>(type));
    }

    nghttp2_session* raw_session = nullptr;
    const int result = role_ == http_connection_role::client ? nghttp2_session_client_new3(&raw_session, callbacks.get(), this, option.get(), &memory_table_) : nghttp2_session_server_new3(&raw_session, callbacks.get(), this, option.get(), &memory_table_);
    memory_.throw_if_nomem(result, NGHTTP2_ERR_NOMEM);
    if (result != 0) {
        throw std::runtime_error("nghttp2 failed to create an HTTP/2 session");
    }
    session_.reset(raw_session);
}

void http2_engine::discard_inbound_header_block() noexcept {
    inbound_header_block_bytes_.reset();
    inbound_header_block_stream_id_ = 0;
    end_header_block_on_payload_end_ = false;
    header_block_.reset();
}

bool http2_engine::record_failure(http2_error_code error) noexcept {
    if (connection_error_) {
        return false;
    }
    connection_error_ = error;
    discard_inbound_header_block();
    progress_.mark_wake_all();
    return true;
}

void http2_engine::fail_connection(http2_error_code error) {
    if (!record_failure(error)) {
        return;
    }
    // Queues GOAWAY(error) and makes nghttp2 ignore every later inbound frame.
    memory_.throw_if_nomem(nghttp2_session_terminate_session(session_.get(), static_cast<std::uint32_t>(error)), NGHTTP2_ERR_NOMEM);
}

void http2_engine::fail_on_nghttp2_error(int error) {
    auto failure = callback_failure_.take();
    auto code = http2_error_code::internal_error;
    switch (error) {
        case NGHTTP2_ERR_FLOODED:
        case NGHTTP2_ERR_TOO_MANY_CONTINUATIONS:
        case NGHTTP2_ERR_SETTINGS_EXPECTED:
            code = error == NGHTTP2_ERR_SETTINGS_EXPECTED ? http2_error_code::protocol_error : http2_error_code::enhance_your_calm;
            break;
        case NGHTTP2_ERR_BAD_CLIENT_MAGIC:
            code = http2_error_code::protocol_error;
            break;
        default:
            break;
    }
    if (!nghttp2_is_fatal(error)) {
        fail_connection(code);
        return;
    }
    // NGHTTP2_ERR_FATAL permits only session_del from here on. In
    // particular, neither terminate_session nor mem_send2 is legal.
    const bool first = record_failure(code);
    if (failure) {
        std::rethrow_exception(failure);
    }
    memory_.throw_if_nomem(error, NGHTTP2_ERR_NOMEM);
    if (first) {
        // RFC 9113 §6.8: emit the terminal GOAWAY from our own admission
        // boundary, without flushing any pending work in the failed codec.
        std::array<std::byte, http2_frame_header_bytes + 8> frame;
        write_http2_wire_frame_header(frame, 8, NGHTTP2_GOAWAY, 0, 0);
        write_http2_stream_id(std::span(frame).subspan(http2_frame_header_bytes), last_peer_stream_id_);
        write_http2_stream_id(std::span(frame).last(4), static_cast<std::uint32_t>(code));
        output_.append_segment(as_chars(frame), {});
    }
}

void http2_engine::check_nghttp2(int result) {
    if (result >= 0) {
        return;
    }
    if (nghttp2_is_fatal(result)) {
        fail_on_nghttp2_error(result);
        throw std::runtime_error(nghttp2_strerror(result));
    }
    throw std::logic_error(nghttp2_strerror(result));
}

void http2_engine::flush_session() {
    try {
        for (;;) {
            const std::uint8_t* data = nullptr;
            const auto produced = nghttp2_session_mem_send2(session_.get(), &data);
            if (produced <= 0) {
                callback_failure_.rethrow_if_failed();
                // HPACK allocation failure can queue GOAWAY without a negative
                // mem_send2 result. Never report that submission as successful.
                memory_.rethrow_if_failed();
                if (produced == 0) {
                    break;
                }
                memory_.throw_if_nomem(produced, NGHTTP2_ERR_NOMEM);
                throw std::runtime_error(nghttp2_strerror(static_cast<int>(produced)));
            }
            // DATA bypasses this path through append_data_frame; every chunk
            // here is one control frame or the client connection preface.
            output_.append_segment(bytes_view(data, static_cast<std::size_t>(produced)), {});
        }
    } catch (...) {
        // Neither the native encoder state nor its queued bytes can roll back.
        record_failure(http2_error_code::internal_error);
        throw;
    }
}

int http2_engine::receive_input(std::string_view input) {
    while (!input.empty()) {
        const auto preface_bytes = (std::min)(input.size(), inbound_preface_remaining_);
        std::size_t header_bytes = 0;
        std::size_t payload_bytes = 0;
        if (preface_bytes != 0) {
            // nghttp2 validates the client magic, even when it spans feeds.
            inbound_preface_remaining_ -= preface_bytes;
        } else {
            bool split_payload = false;
            if (inbound_payload_remaining_ == 0) {
                header_bytes = (std::min)(input.size(), http2_frame_header_bytes - inbound_frame_header_size_);
                auto header_view = input.substr(0, header_bytes);
                if (header_bytes != http2_frame_header_bytes) {
                    header_view.copy(inbound_frame_header_.data() + inbound_frame_header_size_, header_bytes);
                    inbound_frame_header_size_ += header_bytes;
                    header_view = {inbound_frame_header_.data(), inbound_frame_header_size_};
                }
                if (const auto header = parse_http2_frame_header(as_bytes(header_view))) {
                    inbound_frame_header_size_ = 0;
                    if (const auto error = account_inbound_header_fragment(*header)) {
                        // Preserve any earlier connection error nghttp2 already
                        // queued, but has not yet reported through on_frame_send.
                        flush_session();
                        fail_connection(*error);
                        return 0;
                    }
                    inbound_payload_remaining_ = header->length_;
                    split_payload = wire_observer_.observes_frames(header->type_, header->length_);
                }
            }
            // Let nghttp2 expose the frame before inspecting any raw entries.
            // Reject invalid overwritten values before it queues a SETTINGS ACK.
            if (!split_payload) {
                payload_bytes = (std::min)(input.size() - header_bytes, inbound_payload_remaining_);
                const auto settings = wire_observer_.on_frame_payload_chunk(input.substr(0, payload_bytes), payload_bytes == inbound_payload_remaining_);
                if (!settings.empty()) {
                    if (const auto error = ordered_settings_error(settings)) {
                        fail_connection(*error);
                        return 0;
                    }
                }
            }
        }

        const auto count = preface_bytes + header_bytes + payload_bytes;
        const auto consumed = nghttp2_session_mem_recv2(session_.get(), reinterpret_cast<const std::uint8_t*>(input.data()), count);
        if (consumed < 0) {
            return static_cast<int>(consumed);
        }
        if (connection_error_) {
            break;
        }
        // No receive callback pauses nghttp2, so it consumes the entire slice.
        input.remove_prefix(count);
        inbound_payload_remaining_ -= payload_bytes;
        if (inbound_payload_remaining_ == 0 && end_header_block_on_payload_end_) {
            inbound_header_block_bytes_.reset();
            inbound_header_block_stream_id_ = 0;
            end_header_block_on_payload_end_ = false;
        }
    }
    return 0;
}

std::optional<http2_error_code> http2_engine::account_inbound_header_fragment(const http2_frame_header& header) noexcept {
    // Let nghttp2 reject a missing initial SETTINGS (RFC 9113 §3.4)
    // before applying the encoded field-block budget to any HEADERS.
    if (!peer_settings_ || header.length_ > local_settings_.max_frame_size_) {
        return std::nullopt;
    }
    if (inbound_header_block_bytes_.has_value()) {
        if (header.type_ != NGHTTP2_CONTINUATION || header.stream_id_ != inbound_header_block_stream_id_) {
            return std::nullopt;
        }
    } else {
        if (header.type_ != NGHTTP2_HEADERS && header.type_ != NGHTTP2_PUSH_PROMISE) {
            return std::nullopt;
        }
        if (header.stream_id_ == 0 || (header.type_ == NGHTTP2_PUSH_PROMISE && role_ == http_connection_role::server)) {
            return std::nullopt;
        }
        // RFC 9113 §§4.2, 6.2, 6.6: the flags alone fix the minimum
        // prefix. Missing mandatory bytes are not an invalid padding value.
        const auto prefix = header.type_ == NGHTTP2_PUSH_PROMISE ? 4U : ((header.flags_ & NGHTTP2_FLAG_PRIORITY) != 0 ? 5U : 0U);
        if (header.length_ < prefix + static_cast<unsigned>((header.flags_ & NGHTTP2_FLAG_PADDED) != 0)) {
            return http2_error_code::frame_size_error;
        }
        inbound_header_block_bytes_ = 0;
        inbound_header_block_stream_id_ = header.stream_id_;
        inbound_header_block_is_push_ = header.type_ == NGHTTP2_PUSH_PROMISE;
    }
    const auto used = *inbound_header_block_bytes_;
    const auto limit = std::uint64_t{4} * local_settings_.max_header_list_size_;
    if (header.length_ > limit - used) {
        // Even when fields are discarded, skipping part of their
        // encoded block would desynchronize HPACK (RFC 9113 §4.3).
        return http2_error_code::compression_error;
    }
    inbound_header_block_bytes_ = used + header.length_;
    end_header_block_on_payload_end_ = (header.flags_ & NGHTTP2_FLAG_END_HEADERS) != 0;
    return std::nullopt;
}

http_multiplex_progress_view http_multiplex_progress_access::peek(const http2_connection& connection) noexcept {
    const auto& tracker = connection.impl_->progress_;
    return {.dirty_streams_ = tracker.dirty_streams(), .wake_all_ = tracker.wake_all()};
}

void http_multiplex_progress_access::clear(http2_connection& connection) noexcept {
    connection.impl_->progress_.clear();
}

bool http_multiplex_progress_access::receiving_headers(const http2_connection& connection, http_stream_id stream_id) noexcept {
    const auto& engine = *connection.impl_;
    return engine.inbound_header_block_stream_id_ != 0 && engine.inbound_header_block_stream_id_ == stream_id && !engine.inbound_header_block_is_push_;
}

std::size_t http_multiplex_progress_access::pending_output_bytes(const http2_connection& connection) noexcept {
    return connection.impl_->output_.pending_bytes();
}

void http_multiplex_progress_access::observe_retired_resets(http2_connection& connection, retired_reset_observer observer, void* context) noexcept {
    connection.impl_->retired_reset_observer_ = observer;
    connection.impl_->retired_reset_context_ = context;
}

}  // namespace ruvia::detail

namespace ruvia {

http2_connection::http2_connection(const detail::http2_engine_options& options) {
    const auto& s = options.settings_;
    if (s.max_non_progress_frames_ == 0) {
        throw std::invalid_argument("HTTP/2 non-progress frame budget must be positive");
    }
    if (s.max_concurrent_streams_ == 0 || s.max_concurrent_streams_ > 65536 || s.initial_window_size_ > 0x7fffffffU || s.max_frame_size_ < http2_default_max_frame_size || s.max_frame_size_ > http2_max_frame_size || s.max_header_list_size_ == 0 || !detail::is_valid_http_request_target_policy(s.request_target_policy_)) {
        throw std::invalid_argument("invalid HTTP/2 local SETTINGS options");
    }
    impl_ = std::make_unique<detail::http2_engine>(options);
}

http2_connection http2_connection::server(const http2_server_options& options) {
    return http2_connection({.role_ = http_connection_role::server, .settings_ = options.settings_, .observers_ = options.observers_, .memory_ = options.memory_, .enable_connect_protocol_ = options.enable_connect_protocol_, .receive_frame_metadata_ = options.receive_frame_metadata_});
}

http2_connection http2_connection::client(const http2_client_options& options) {
    return http2_connection({.role_ = http_connection_role::client, .settings_ = options.settings_, .observers_ = options.observers_, .memory_ = options.memory_, .enable_push_ = options.enable_push_, .receive_origin_advertisements_ = options.receive_origin_advertisements_, .receive_frame_metadata_ = options.receive_frame_metadata_});
}

http2_connection::~http2_connection() = default;
http2_connection::http2_connection(http2_connection&&) noexcept = default;
http2_connection& http2_connection::operator=(http2_connection&&) noexcept = default;

http_connection_role http2_connection::role() const noexcept {
    return impl_->role_;
}

http2_settings http2_connection::local_settings() const noexcept {
    return impl_->local_settings_;
}

bool http2_connection::header_block_in_progress() const noexcept {
    return impl_->inbound_header_block_bytes_.has_value();
}

const std::optional<http2_peer_settings>& http2_connection::peer_settings() const& noexcept {
    return impl_->peer_settings_;
}

std::uint64_t http2_connection::received_stream_progress() const noexcept {
    return impl_->received_stream_progress_;
}

http2_feed_status http2_connection::feed(borrowed_text input) & {
    auto& engine = *impl_;
    if (!engine.events_.empty()) {
        return http2_feed_status::events_pending;
    }
    engine.progress_.clear();
    if (engine.connection_error_) {
        engine.progress_.mark_wake_all();
        return http2_feed_status::protocol_failure;
    }
    const auto error = engine.receive_input(input.view());
    if (error < 0) {
        engine.fail_on_nghttp2_error(error);
        if (nghttp2_is_fatal(error)) {
            return http2_feed_status::protocol_failure;
        }
    }
    engine.flush_session();
    return engine.connection_error_ ? http2_feed_status::protocol_failure : http2_feed_status::accepted;
}

std::optional<http2_event> http2_connection::next_event() & {
    auto& engine = *impl_;
    auto& credit_target = *engine.credit_target_;
    const auto lookup = [&engine](http_stream_id id) {
        return engine.streams_.find(static_cast<std::uint32_t>(id));
    };
    return engine.events_.next(lookup, [&credit_target]<typename record_type>(record_type&& record) {
        if constexpr (std::is_same_v<record_type, detail::http2_data_record>) {
            return http2_event(detail::http_stream_event_access::make<http_stream_data_event>(record.stream_id_, record.kind_, byte_view{record.bytes_, record.size_}, false, credit_target));
        } else {
            return http2_event(std::move(record));
        }
    });
}

http2_output_batch_result http2_connection::drain_output_batch(std::size_t max_bytes, std::string& output, http2_data_output_observer observer, void* observer_context) {
    auto& engine = *impl_;
    const auto result_value = engine.output_.drain_batch(max_bytes, output, observer, observer_context);
    if (result_value.status_ == http2_output_batch_status::drained && !engine.output_.wants_write()) {
        engine.abuse_budgets_.reset_undrained_control_frames();
    }
    return result_value;
}

bool http2_connection::wants_write() const noexcept {
    return impl_->output_.wants_write();
}

std::size_t http2_connection::live_native_memory_bytes() const noexcept {
    return impl_->memory_.live_bytes();
}

namespace detail {

void http2_output_buffer::append_segment(std::string_view prefix, data_payload data) {
    const auto size = prefix.size() + data.bytes_.size() + data.padding_;
    if (!std::in_range<std::uint32_t>(size)) {
        throw std::length_error("HTTP/2 output buffer size overflow");
    }
    if (segments_.size() == segments_.capacity()) {
        if (observer_depth_ == 0 && segment_offset_ != 0 && segment_offset_ >= segments_.size() - segment_offset_) {
            segments_.erase(segments_.begin(), segments_.begin() + static_cast<std::ptrdiff_t>(segment_offset_));
            segment_offset_ = 0;
        } else {
            reserve_geometric(segments_, segments_.size() + 1);
        }
    }
    const std::size_t data_payload_bytes = data.stream_id_ != 0 ? size - http2_frame_header_bytes : 0;
    std::size_t* pending_counter = nullptr;
    bool inserted_counter = false;
    if (data_payload_bytes != 0) {
        auto [counter, inserted] = pending_data_by_stream_.try_emplace(data.stream_id_, std::size_t{0});
        pending_counter = counter;
        inserted_counter = inserted;
    }
    std::span<char> dst;
    try {
        dst = bytes_.prepare(size);
    } catch (...) {
        if (inserted_counter) {
            pending_data_by_stream_.erase(data.stream_id_);
        }
        throw;
    }
    char* cursor = dst.data();
    if (!prefix.empty()) {
        std::memcpy(cursor, prefix.data(), prefix.size());
        cursor += prefix.size();
    }
    if (data.padding_ != 0) {
        *cursor++ = static_cast<char>(data.padding_ - 1);
    }
    if (!data.bytes_.empty()) {
        std::memcpy(cursor, data.bytes_.data(), data.bytes_.size());
        cursor += data.bytes_.size();
    }
    if (data.padding_ > 1) {
        std::memset(cursor, 0, data.padding_ - 1);
    }
    bytes_.commit(size);
    segments_.push_back({static_cast<std::uint32_t>(size), data.stream_id_});
    if (pending_counter != nullptr) {
        *pending_counter += data_payload_bytes;
    }
}

http2_output_batch_result http2_output_buffer::drain_batch(std::size_t max_bytes, std::string& into, http2_data_output_observer observer, void* observer_context) {
    if (!wants_write()) {
        return {http2_output_batch_status::empty, 0};
    }
    const auto first = segment_offset_;
    auto last = segments_.size();
    auto batch_bytes = bytes_.size();
    if (batch_bytes > max_bytes) {
        batch_bytes = segments_[first].wire_bytes_;
        last = first + 1;
        while (last < segments_.size() && batch_bytes + segments_[last].wire_bytes_ <= max_bytes) {
            batch_bytes += segments_[last].wire_bytes_;
            ++last;
        }
    }
    into.append(bytes_.data(), batch_bytes);
    bytes_.consume(batch_bytes);
    if (bytes_.empty()) {
        bytes_.clear_retaining_small();
    }
    segment_offset_ = last;
    for (auto index = first; index < last; ++index) {
        const auto segment = segments_[index];
        if (segment.data_stream_id_ != 0) {
            const auto payload_bytes = segment.wire_bytes_ - http2_frame_header_bytes;
            if (payload_bytes != 0) {
                if (auto* counter = pending_data_by_stream_.find(segment.data_stream_id_)) {
                    *counter -= payload_bytes;
                    if (*counter == 0) {
                        pending_data_by_stream_.erase(segment.data_stream_id_);
                    }
                }
            }
        }
    }
    if (observer != nullptr) {
        ++observer_depth_;
        for (auto index = first; index < last; ++index) {
            const auto segment = segments_[index];
            if (segment.data_stream_id_ != 0) {
                observer(observer_context, segment.data_stream_id_, segment.wire_bytes_ - http2_frame_header_bytes);
            }
        }
        --observer_depth_;
    }
    if (observer_depth_ == 0 && segment_offset_ == segments_.size()) {
        segments_.clear();
        segment_offset_ = 0;
    }
    return {http2_output_batch_status::drained, batch_bytes};
}

}  // namespace detail

}  // namespace ruvia
