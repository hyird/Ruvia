#pragma once

#ifdef RUVIA_ENABLE_HTTP2

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/detail/http_stream_submission.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http2_observation.h"
#include "ruvia/http2_push.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_codec_memory.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/websocket_client_handshake.h"

namespace ruvia {

class http2_connection;
namespace detail {
class http2_engine;
struct http2_engine_options;
class http2_stream_state;
}  // namespace detail

enum class http2_stream_receive_status : std::uint8_t {
    open,
    ended,
    closed,
};

// Applied non-ACK SETTINGS entries (boxed in http2_event).
class http2_received_settings final {
public:
    static constexpr std::size_t max_frame_entries = http2_max_frame_settings_entries;
    static constexpr std::size_t max_entries = max_frame_entries + 1;

    http2_received_settings() = default;
    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }
    // Throws std::out_of_range if index >= size().
    [[nodiscard]] http2_setting_entry at(std::size_t index) const;

private:
    friend class http2_connection;
    friend class detail::http2_engine;
    std::array<http2_setting_entry, max_entries> entries_{};
    std::size_t size_{0};
};

struct http2_received_window_update final {
    http_stream_id stream_id_{0};
    std::uint32_t increment_{0};
};

// Peer SETTINGS values currently in force (RFC 9113 §6.5.2).
struct http2_peer_settings final {
    bool enable_connect_protocol_{false};
    bool enable_push_{true};
    bool no_rfc7540_priorities_{false};
    std::uint32_t max_concurrent_streams_{0xffffffffU};
    std::uint32_t max_frame_size_{16384};
    std::uint32_t max_header_list_size_{0xffffffffU};

    [[nodiscard]] friend constexpr bool operator==(const http2_peer_settings&, const http2_peer_settings&) noexcept = default;
};

struct http2_send_window_state final {
    std::int32_t connection_window_{0};
    std::int32_t stream_window_{0};
    std::uint32_t available_{0};
};

// All-or-nothing span consumption: events_pending consumes nothing; others consume all.
enum class http2_feed_status : std::uint8_t {
    events_pending,
    accepted,
    protocol_failure,
};

enum class http2_output_batch_status : std::uint8_t { drained,
    empty };

struct http2_output_batch_result final {
    http2_output_batch_status status_{http2_output_batch_status::empty};
    std::size_t bytes_{0};
};
using http2_data_output_observer = void (*)(void*, http_stream_id, std::size_t) noexcept;

class http2_goaway_event final {
public:
    [[nodiscard]] http_stream_id last_stream_id() const noexcept {
        return last_stream_id_;
    }
    [[nodiscard]] http2_error_code received_error() const noexcept {
        return error_;
    }
    [[nodiscard]] http2_error_code error() const noexcept {
        return effective_http_error(error_);
    }

private:
    friend class http2_connection;
    friend class detail::http2_engine;
    constexpr http2_goaway_event(http_stream_id last_stream_id, http2_error_code error) noexcept :
        last_stream_id_(last_stream_id),
        error_(error) {}
    http_stream_id last_stream_id_;
    http2_error_code error_;
};

class http2_event final : public detail::http_stream_event_accessors<http2_event, http2_error_code> {
public:
    http2_event(const http2_event&) = delete;
    http2_event& operator=(const http2_event&) = delete;
    http2_event(http2_event&&) noexcept = default;
    http2_event& operator=(http2_event&&) = delete;

    [[nodiscard]] const http2_goaway_event* goaway() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http2_goaway_event>(&value_);
    }
    const http2_goaway_event* goaway() const&& = delete;

    [[nodiscard]] http_alternative_service_advertisement* alternative_service_advertisement() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_alternative_service_advertisement>(&value_);
    }
    [[nodiscard]] const http_alternative_service_advertisement* alternative_service_advertisement() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_alternative_service_advertisement>(&value_);
    }
    const http_alternative_service_advertisement* alternative_service_advertisement() const&& = delete;

    [[nodiscard]] const http_priority_update* priority_update() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_priority_update>(&value_);
    }
    const http_priority_update* priority_update() const&& = delete;

    // Peer frame metadata (produced only when receive_frame_metadata_ is enabled).
    [[nodiscard]] const http2_received_settings* received_settings() const& noexcept RUVIA_LIFETIMEBOUND {
        const auto* boxed = std::get_if<std::unique_ptr<http2_received_settings>>(&value_);
        return boxed != nullptr ? boxed->get() : nullptr;
    }
    const http2_received_settings* received_settings() const&& = delete;
    [[nodiscard]] const http2_received_window_update* received_window_update() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http2_received_window_update>(&value_);
    }
    const http2_received_window_update* received_window_update() const&& = delete;
    [[nodiscard]] const http2_received_priority* received_priority() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http2_received_priority>(&value_);
    }
    const http2_received_priority* received_priority() const&& = delete;

    [[nodiscard]] http2_push_promise_event* push_promise() & noexcept RUVIA_LIFETIMEBOUND {
        auto* boxed = std::get_if<std::unique_ptr<http2_push_promise_event>>(&value_);
        return boxed != nullptr ? boxed->get() : nullptr;
    }
    [[nodiscard]] const http2_push_promise_event* push_promise() const& noexcept RUVIA_LIFETIMEBOUND {
        const auto* boxed = std::get_if<std::unique_ptr<http2_push_promise_event>>(&value_);
        return boxed != nullptr ? boxed->get() : nullptr;
    }
    const http2_push_promise_event* push_promise() const&& = delete;

private:
    friend class detail::http_stream_event_accessors<http2_event, http2_error_code>;
    friend struct detail::http_stream_event_access;
    friend class http2_connection;
    friend class detail::http2_engine;
    using value_type = std::variant<http_stream_informational_head_event, http_stream_request_head_event, http_stream_response_head_event, http_stream_data_event, http_stream_message_end_event, http_stream_tunnel_end_event, stream_closed_type, http_stream_request_unprocessed_event, http2_goaway_event, std::unique_ptr<http2_push_promise_event>, http_priority_update, http_origin_advertisement, http_alternative_service_advertisement, std::unique_ptr<http2_received_settings>, http2_received_window_update, http2_received_priority>;
    template <typename event_type>
        requires(!std::same_as<std::remove_cvref_t<event_type>, http2_event>)
    explicit http2_event(event_type&& event) noexcept(std::is_nothrow_constructible_v<value_type, event_type&&>) :
        value_(std::forward<event_type>(event)) {}
    value_type value_;
};

// Role-independent protocol limits and local parsing policy.
struct http2_settings final {
    std::uint32_t header_table_size_{4096};
    std::uint32_t max_concurrent_streams_{128};
    std::uint32_t initial_window_size_{1024 * 1024};
    std::uint32_t max_frame_size_{http2_default_max_frame_size};
    std::uint32_t max_header_list_size_{static_cast<std::uint32_t>(max_http_header_bytes)};
    std::uint32_t max_non_progress_frames_{1000};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
};

struct http2_server_options final {
    http2_settings settings_{};
    bool enable_connect_protocol_{true};
    bool receive_frame_metadata_{false};
    http2_observers observers_{};
    http_codec_memory_options memory_{};
};

struct http2_client_options final {
    http2_settings settings_{};
    bool enable_push_{false};
    // Enable only on authenticated h2 origin connections (RFC 8336).
    bool receive_origin_advertisements_{false};
    bool receive_frame_metadata_{false};
    http2_observers observers_{};
    http_codec_memory_options memory_{};
};

// Sans-I/O HTTP/2 connection backed by nghttp2.
// Accepted feed() storage must stay alive until all its events and borrowed DATA
// views expire; a subsequent feed() may invalidate them. Allocation/callback
// failures poison the connection and rethrow without rollback.
class http2_connection final : public detail::http_stream_submission<http2_connection> {
public:
    [[nodiscard]] static http2_connection server(const http2_server_options& options = {});
    [[nodiscard]] static http2_connection client(const http2_client_options& options = {});
    ~http2_connection();
    http2_connection(const http2_connection&) = delete;
    http2_connection& operator=(const http2_connection&) = delete;
    http2_connection(http2_connection&&) noexcept;
    http2_connection& operator=(http2_connection&&) noexcept;

    [[nodiscard]] http_connection_role role() const noexcept;
    [[nodiscard]] http2_settings local_settings() const noexcept;
    // nullopt until the peer's first SETTINGS frame arrives.
    [[nodiscard]] const std::optional<http2_peer_settings>& peer_settings() const& noexcept RUVIA_LIFETIMEBOUND;
    const std::optional<http2_peer_settings>& peer_settings() const&& = delete;
    [[nodiscard]] bool header_block_in_progress() const noexcept;
    // Monotonic count of receive steps that advanced a stream.
    [[nodiscard]] std::uint64_t received_stream_progress() const noexcept;
    [[nodiscard]] http2_feed_status feed(borrowed_text input) &;
    http2_feed_status feed(borrowed_text) && = delete;
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, borrowed_text> && std::convertible_to<bytes_type&&, borrowed_bytes>)
    [[nodiscard]] http2_feed_status feed(bytes_type&& input) & {
        return feed(borrowed_text(as_chars(borrowed_bytes(std::forward<bytes_type>(input)).view())));
    }
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, borrowed_text> && std::convertible_to<bytes_type&&, borrowed_bytes>)
    http2_feed_status feed(bytes_type&&) && = delete;
    // Transfers the next event and any DATA credit; DATA views borrow feed() input.
    [[nodiscard]] std::optional<http2_event> next_event() &;
    std::optional<http2_event> next_event() && = delete;
    // Appends whole frame boundaries (the first frame may exceed max_bytes).
    [[nodiscard]] http2_output_batch_result drain_output_batch(std::size_t max_bytes, std::string& output, http2_data_output_observer observer = nullptr, void* observer_context = nullptr);
    [[nodiscard]] bool wants_write() const noexcept;

    [[nodiscard]] std::size_t available_request_streams(std::size_t local_limit) const noexcept;
    [[nodiscard]] tl::expected<http_stream_id, http_submit_status> submit_request_head(const http_request_head_view& request);
    [[nodiscard]] tl::expected<http_stream_id, http_submit_status> submit_websocket_request_head(const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers = {}, http_request_field_source source = http_request_field_source::generated);
    // Serializes up to min(bytes.size(), max_payload_bytes, available window).
    // Throws std::logic_error if the stream is not open for content.
    [[nodiscard]] http_data_submit_result submit_data(http_stream_id stream_id, std::string_view bytes, http_stream_end end_stream = http_stream_end::keep_open, std::size_t max_payload_bytes = (std::numeric_limits<std::size_t>::max)());
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, std::string_view> && std::convertible_to<bytes_type&&, byte_view>)
    [[nodiscard]] http_data_submit_result submit_data(http_stream_id stream_id, bytes_type&& bytes, http_stream_end end_stream = http_stream_end::keep_open, std::size_t max_payload_bytes = (std::numeric_limits<std::size_t>::max)()) {
        return submit_data(stream_id, as_chars(byte_view(std::forward<bytes_type>(bytes))), end_stream, max_payload_bytes);
    }
    [[nodiscard]] tl::expected<http_stream_request_head_event, http_submit_status> submit_push_request(http_stream_id associated_stream_id, const http_request_head_view& request);

    [[nodiscard]] http_submit_status submit_origin_advertisement(argument_list<std::string_view> origins);
    [[nodiscard]] http_submit_status submit_alternative_service_advertisement(http_stream_id stream_id, std::string_view origin, std::string_view field_value);
    [[nodiscard]] http_submit_status submit_priority_update(http_stream_id stream_id, http_priority_fields fields);

    // RFC 9113 §8.7: a server may use refused_stream only before passing
    // the request to the application. A submitted response or associated
    // push makes this guarantee impossible and returns invalid_state.
    [[nodiscard]] http_submit_status submit_reset(http_stream_id stream_id, http2_error_code error);
    [[nodiscard]] http_submit_status submit_ping();
    [[nodiscard]] http_submit_status submit_max_concurrent_streams(std::uint32_t limit);
    [[nodiscard]] std::size_t pending_data_output_bytes(http_stream_id stream_id) const noexcept;
    [[nodiscard]] std::optional<http2_send_window_state> send_window_state(http_stream_id stream_id) const noexcept;
    [[nodiscard]] bool stream_aborted(http_stream_id stream_id) const noexcept;
    [[nodiscard]] http2_stream_receive_status stream_receive_status(http_stream_id stream_id) const noexcept;
    [[nodiscard]] http_submit_status begin_drain();
    [[nodiscard]] http_submit_status finish_drain();
    void terminate(http2_error_code error);
    [[nodiscard]] bool local_draining() const noexcept;
    [[nodiscard]] bool peer_draining() const noexcept;
    [[nodiscard]] bool draining() const noexcept;
    [[nodiscard]] bool drain_final() const noexcept;
    [[nodiscard]] bool drained() const noexcept;
    [[nodiscard]] std::optional<http2_error_code> connection_error() const noexcept;
    [[nodiscard]] std::size_t live_native_memory_bytes() const noexcept;

private:
    friend struct detail::http_multiplex_progress_access;
    friend class detail::http_stream_submission<http2_connection>;
    explicit http2_connection(const detail::http2_engine_options& options);
    std::unique_ptr<detail::http2_engine> impl_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP2
