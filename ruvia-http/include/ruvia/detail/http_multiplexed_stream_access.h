#pragma once

#include <array>
#include <cstddef>
#include <span>
#include <utility>

#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_multiplexed_stream.h"

namespace ruvia {

class http2_connection;
class http3_connection;
struct http3_codec_options;
struct http3_server_options;
struct http3_stream_output;
struct http3_wire_settings;

namespace detail {

// Stream events are produced by the stream engines only.
struct http_stream_event_access final {
    template <typename event_type, typename... argument_types>
    [[nodiscard]] static event_type make(argument_types&&... arguments) {
        return event_type(std::forward<argument_types>(arguments)...);
    }
};

class http_multiplex_progress_tracker final {
public:
    static constexpr std::size_t inline_capacity = 32;

    constexpr void clear() noexcept {
        size_ = 0;
        wake_all_ = false;
    }

    constexpr void mark_wake_all() noexcept {
        size_ = 0;
        wake_all_ = true;
    }

    constexpr void mark_stream(http_stream_id stream_id) noexcept {
        if (wake_all_) {
            return;
        }
        for (std::size_t index = 0; index < size_; ++index) {
            if (streams_[index] == stream_id) {
                return;
            }
        }
        if (size_ < inline_capacity) {
            streams_[size_++] = stream_id;
        } else {
            mark_wake_all();
        }
    }

    [[nodiscard]] constexpr bool wake_all() const noexcept {
        return wake_all_;
    }

    [[nodiscard]] constexpr std::span<const http_stream_id> dirty_streams() const& noexcept RUVIA_LIFETIMEBOUND {
        return wake_all_ ? std::span<const http_stream_id>{} : std::span<const http_stream_id>(streams_.data(), size_);
    }
    std::span<const http_stream_id> dirty_streams() const&& = delete;

private:
    std::array<http_stream_id, inline_capacity> streams_{};
    std::size_t size_{0};
    bool wake_all_{false};
};

struct http_multiplex_progress_view final {
    std::span<const http_stream_id> dirty_streams_{};
    bool wake_all_{false};
};

struct http_multiplex_progress_access final {
#ifdef RUVIA_ENABLE_HTTP2
    [[nodiscard]] static http_multiplex_progress_view peek(const http2_connection& connection RUVIA_LIFETIMEBOUND) noexcept;
    [[nodiscard]] static std::span<const http_stream_id> dirty_streams(const http2_connection& connection RUVIA_LIFETIMEBOUND) noexcept {
        return peek(connection).dirty_streams_;
    }
    [[nodiscard]] static bool wake_all(const http2_connection& connection) noexcept {
        return peek(connection).wake_all_;
    }
    static void clear(http2_connection& connection) noexcept;
    // A field section can span input calls without a published stream event.
    // PUSH_PROMISE is not a response on its associated stream.
    [[nodiscard]] static bool receiving_headers(const http2_connection& connection, http_stream_id stream_id) noexcept;
    // All serialized bytes still owned by the codec, including HEADERS,
    // CONTINUATION and zero-length DATA. Drained batches belong to the writer.
    [[nodiscard]] static std::size_t pending_output_bytes(const http2_connection& connection) noexcept;

    // A peer can reset a stream after both halves retired in the codec but
    // before the transport wrote the serialized response. This notification
    // is private to the writer; it does not reopen the stream's event history.
    using retired_reset_observer = void (*)(void*, http_stream_id) noexcept;
    static void observe_retired_resets(http2_connection& connection, retired_reset_observer observer, void* context) noexcept;
#endif
#ifdef RUVIA_ENABLE_HTTP3
    [[nodiscard]] static http_multiplex_progress_view peek(const http3_connection& connection RUVIA_LIFETIMEBOUND) noexcept;
    [[nodiscard]] static std::span<const http_stream_id> dirty_streams(const http3_connection& connection RUVIA_LIFETIMEBOUND) noexcept {
        return peek(connection).dirty_streams_;
    }
    [[nodiscard]] static bool wake_all(const http3_connection& connection) noexcept {
        return peek(connection).wake_all_;
    }
    static void clear(http3_connection& connection) noexcept;
    [[nodiscard]] static bool receiving_headers(const http3_connection& connection, http_stream_id stream_id) noexcept;
#endif
};

#ifdef RUVIA_ENABLE_HTTP3
// Transport-coupled hooks on http3_connection used by ruvia-web's QUIC driver.
struct http3_transport_access final {
    [[nodiscard]] static http3_connection make_server(const http3_server_options& options, std::uint64_t initial_client_stream_limit, const http3_codec_options& codec);
    static void begin_packet_input(http3_connection& connection) noexcept;
    static void end_packet_input(http3_connection& connection) noexcept;
    static void mark_early_data(http3_connection& connection, http_stream_id stream_id);
    static void mark_progress_wake_all(http3_connection& connection) noexcept;
    [[nodiscard]] static bool accept_peer_stream(http3_connection& connection, http_stream_id stream_id) noexcept;
    [[nodiscard]] static bool can_send_datagram(const http3_connection& connection, http_stream_id stream_id) noexcept;
    [[nodiscard]] static bool can_flush_datagram(const http3_connection& connection, http_stream_id stream_id) noexcept;
    static void remember_peer_settings(http3_connection& connection, http3_wire_settings settings) noexcept;
    [[nodiscard]] static bool events_pending(const http3_connection& connection) noexcept;
    static void rethrow_if_failed(http3_connection& connection);
    [[nodiscard]] static std::size_t count_accepted_data(http3_connection& connection, const http3_stream_output& output, std::size_t bytes) noexcept;
};
#endif

}  // namespace detail

}  // namespace ruvia
