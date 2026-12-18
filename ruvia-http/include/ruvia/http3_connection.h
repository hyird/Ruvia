#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <ctime>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_observation.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_header.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_body.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/websocket_client_handshake.h"
#include "ruvia/websocket_handshake_common.h"

namespace ruvia {

class http3_quic_connection;
class http_codec_memory;

namespace detail {
class http_c_library_memory;
struct http3_engine_options;
}  // namespace detail

enum class http3_transport_status : std::uint8_t {
    accepted,
    would_block,
    events_pending,
    closed,
    invalid_state,
    protocol_error,
};

struct http3_transport_result final {
    http3_transport_status status_{http3_transport_status::accepted};
    std::optional<http3_error_code> error_code_{};
    // Framing/QPACK bytes consumed immediately; DATA returns via credit instead.
    std::size_t credit_bytes_{0};
};

enum class http3_transport_action : std::uint8_t {
    stop_sending,
    reset_stream,
};

enum class http3_transport_action_origin : std::uint8_t {
    local,
    peer,
};

class http3_transport_action_event final {
public:
    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] http3_transport_action action() const noexcept {
        return action_;
    }
    [[nodiscard]] http3_error_code error() const noexcept {
        return error_;
    }
    [[nodiscard]] http3_transport_action_origin origin() const noexcept {
        return origin_;
    }

private:
    friend class http3_connection;
    constexpr http3_transport_action_event(http_stream_id stream_id, http3_transport_action action, http3_error_code error, http3_transport_action_origin origin) noexcept :
        stream_id_(stream_id),
        action_(action),
        error_(error),
        origin_(origin) {}
    http_stream_id stream_id_;
    http3_transport_action action_;
    http3_error_code error_;
    http3_transport_action_origin origin_;
};

// Stream bytes consumed asynchronously after read_stream() (return to QUIC flow control).
class http3_deferred_consume_event final {
public:
    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] std::size_t consumed_bytes() const noexcept {
        return bytes_;
    }

private:
    friend class http3_connection;
    constexpr http3_deferred_consume_event(http_stream_id stream_id, std::size_t bytes) noexcept :
        stream_id_(stream_id),
        bytes_(bytes) {}
    http_stream_id stream_id_;
    std::size_t bytes_;
};

// Peer GOAWAY (RFC 9114 §5.2); nullopt denotes the role's maximum ID.
class http3_goaway_event final {
public:
    [[nodiscard]] std::optional<http_stream_id> id() const noexcept {
        return id_;
    }

private:
    friend class http3_connection;
    explicit constexpr http3_goaway_event(std::optional<http_stream_id> id) noexcept :
        id_(id) {}
    std::optional<http_stream_id> id_;
};

// HTTP/3 Datagram (RFC 9297 §2.1); borrows read_datagram() input unless own_data_events_.
class http3_datagram_event final {
public:
    http3_datagram_event(http3_datagram_event&&) noexcept = default;
    http3_datagram_event& operator=(http3_datagram_event&&) = delete;
    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* owned = std::get_if<std::vector<std::byte>>(&payload_)) {
            return *owned;
        }
        if (const auto* small = std::get_if<inline_payload>(&payload_)) {
            return byte_view(small->bytes_).first(small->size_);
        }
        return std::get<byte_view>(payload_);
    }
    byte_view bytes() const&& = delete;
    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
        return as_chars(bytes());
    }
    std::string_view text() const&& = delete;
    [[nodiscard]] std::vector<std::byte> take_bytes() && {
        if (auto* owned = std::get_if<std::vector<std::byte>>(&payload_)) {
            auto result = std::move(*owned);
            payload_ = byte_view{};
            return result;
        }
        const auto view = bytes();
        std::vector<std::byte> result(view.begin(), view.end());
        payload_ = byte_view{};
        return result;
    }
    [[nodiscard]] std::string take_text() && {
        std::string result(text());
        payload_ = byte_view{};
        return result;
    }

private:
    friend class http3_connection;
    static constexpr std::size_t inline_capacity = sizeof(std::vector<std::byte>) - sizeof(std::uint8_t);
    struct inline_payload final {
        std::array<std::byte, inline_capacity> bytes_{};
        std::uint8_t size_{};
    };

    http3_datagram_event(http_stream_id stream_id, byte_view payload, bool own_bytes);
    http_stream_id stream_id_;
    std::variant<std::vector<std::byte>, inline_payload, byte_view> payload_;
};

class http3_event final : public detail::http_stream_event_accessors<http3_event> {
public:
    http3_event(const http3_event&) = delete;
    http3_event& operator=(const http3_event&) = delete;
    http3_event(http3_event&&) noexcept = default;
    http3_event& operator=(http3_event&&) = delete;

    [[nodiscard]] const http3_transport_action_event* transport_action() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http3_transport_action_event>(&value_);
    }
    const http3_transport_action_event* transport_action() const&& = delete;
    [[nodiscard]] const http3_deferred_consume_event* deferred_consume() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http3_deferred_consume_event>(&value_);
    }
    const http3_deferred_consume_event* deferred_consume() const&& = delete;
    [[nodiscard]] const http3_goaway_event* goaway() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http3_goaway_event>(&value_);
    }
    const http3_goaway_event* goaway() const&& = delete;
    [[nodiscard]] http3_datagram_event* datagram() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http3_datagram_event>(&value_);
    }
    [[nodiscard]] const http3_datagram_event* datagram() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http3_datagram_event>(&value_);
    }
    const http3_datagram_event* datagram() const&& = delete;

private:
    friend class detail::http_stream_event_accessors<http3_event>;
    friend class http3_connection;
    using value_type = std::variant<http_stream_request_head_event, http_stream_informational_head_event, http_stream_response_head_event, http_stream_data_event, http_stream_message_end_event, http_stream_tunnel_end_event, http3_transport_action_event, http3_deferred_consume_event, http_stream_closed_event, http_stream_request_unprocessed_event, http3_goaway_event, http3_datagram_event, http_origin_advertisement>;
    template <typename event_type>
        requires(!std::same_as<std::remove_cvref_t<event_type>, http3_event>)
    explicit http3_event(event_type&& event) noexcept(std::is_nothrow_constructible_v<value_type, event_type&&>) :
        value_(std::forward<event_type>(event)) {}
    value_type value_;
};

struct http3_peer_settings final {
    bool enable_connect_protocol_{false};
    bool h3_datagram_{false};
    std::uint64_t max_field_section_size_{UINT64_MAX};
    std::uint64_t qpack_max_dtable_capacity_{0};
    std::uint64_t qpack_blocked_streams_{0};
};

// Quarter Stream ID varint prefix for HTTP/3 Datagrams (RFC 9297 §2.1).
struct http3_datagram_prefix final {
    [[nodiscard]] std::span<const std::byte> bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::span<const std::byte>(bytes_.data(), size_);
    }
    std::span<const std::byte> bytes() const&& = delete;

    std::array<std::byte, 8> bytes_{};
    std::size_t size_{0};
};

struct http3_stream_output final {
    [[nodiscard]] std::size_t byte_size() const noexcept;

    http_stream_id stream_id_{0};
    std::array<std::span<const std::byte>, 16> buffers_{};
    std::size_t buffer_count_{0};
    bool fin_{false};
};

// Synchronous, non-reentrant callback receiving returned DATA credit.
using http3_received_data_credit_sink = void (*)(void* context, http_stream_id stream_id, std::size_t bytes) noexcept;

struct http3_server_options final {
    std::uint64_t max_field_section_size_{64 * 1024};
    std::size_t max_concurrent_streams_{100};
    std::uint64_t qpack_max_dtable_capacity_{4096};
    std::uint64_t qpack_blocked_streams_{16};
    std::size_t max_stream_output_bytes_{256 * 1024};
    bool enable_connect_protocol_{false};
    bool enable_h3_datagram_{false};
    bool own_data_events_{false};
    borrowed_span<std::string_view> origins_{};
    http3_received_data_credit_sink received_data_credit_sink_{nullptr};
    void* received_data_credit_context_{nullptr};
    http3_frame_observer frame_observer_{nullptr};
    http3_field_observer field_observer_{nullptr};
    void* observer_context_{nullptr};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
};

struct http3_client_options final {
    std::uint64_t max_field_section_size_{64 * 1024};
    std::size_t max_concurrent_streams_{100};
    std::uint64_t qpack_max_dtable_capacity_{4096};
    std::uint64_t qpack_blocked_streams_{16};
    std::size_t max_stream_output_bytes_{256 * 1024};
    bool enable_h3_datagram_{false};
    bool own_data_events_{false};
    http3_received_data_credit_sink received_data_credit_sink_{nullptr};
    void* received_data_credit_context_{nullptr};
    http3_frame_observer frame_observer_{nullptr};
    http3_field_observer field_observer_{nullptr};
    void* observer_context_{nullptr};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
};

// Sans-I/O HTTP/3 stream codec backed by nghttp3.
// With own_data_events_ off, borrowed DATA views stay valid until next_event()
// drains all events from that read_stream() call.
class http3_connection final {
public:
    [[nodiscard]] static http3_connection client(http3_client_options options = {});
    [[nodiscard]] static http3_connection server(http3_server_options options = {});

    ~http3_connection();
    http3_connection(const http3_connection&) = delete;
    http3_connection& operator=(const http3_connection&) = delete;
    http3_connection(http3_connection&&) noexcept;
    http3_connection& operator=(http3_connection&&) noexcept;

    [[nodiscard]] http_connection_role role() const noexcept;
    [[nodiscard]] http3_transport_status bind_control_streams(http_stream_id control_stream_id, http_stream_id qpack_encoder_stream_id, http_stream_id qpack_decoder_stream_id);

    // ts_nanoseconds is monotonic and non-decreasing.
    [[nodiscard]] http3_transport_result read_stream(http_stream_id stream_id, std::span<const std::byte> bytes, http_stream_end end_stream, std::uint64_t ts_nanoseconds) &;
    http3_transport_result read_stream(http_stream_id, std::span<const std::byte>, http_stream_end, std::uint64_t) && = delete;
    template <detail::temporary_owning_contiguous_range<std::byte> bytes_type>
        requires(!std::same_as<std::remove_cvref_t<bytes_type>, borrowed_span<std::byte>>)
    http3_transport_result read_stream(http_stream_id, bytes_type&&, http_stream_end, std::uint64_t) = delete;
    http3_transport_result read_stream(http_stream_id, std::initializer_list<std::byte>, http_stream_end, std::uint64_t) = delete;
    [[nodiscard]] std::optional<http3_event> next_event() &;
    std::optional<http3_event> next_event() && = delete;

    // Output buffers remain valid through commit_output() and until acknowledge_output().
    [[nodiscard]] http3_transport_result peek_output(std::size_t max_bytes, http3_stream_output& output);
    [[nodiscard]] http3_transport_status commit_output(http_stream_id stream_id, std::size_t bytes);
    [[nodiscard]] http3_transport_status acknowledge_output(http_stream_id stream_id, std::uint64_t bytes);
    [[nodiscard]] http3_transport_status block_stream(http_stream_id stream_id) noexcept;
    [[nodiscard]] http3_transport_status unblock_stream(http_stream_id stream_id);

    [[nodiscard]] http3_transport_status shutdown_stream_read(http_stream_id stream_id, std::optional<http3_error_code> peer_error = std::nullopt);
    [[nodiscard]] http3_transport_status shutdown_stream_write(http_stream_id stream_id, std::optional<http3_error_code> peer_error = std::nullopt);
    void set_max_client_streams_bidi(std::uint64_t max_streams) noexcept;

    [[nodiscard]] http_submit_status submit_request_head(http_stream_id stream_id, const http_request_head_view& request);
    [[nodiscard]] http_submit_status submit_websocket_request_head(http_stream_id stream_id, const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers = {}, http_request_field_source source = http_request_field_source::generated);
    // Throws std::logic_error if content is not open.
    [[nodiscard]] http_data_submit_result submit_data(http_stream_id stream_id, std::string_view bytes, http_stream_end end_stream = http_stream_end::keep_open);
    template <std::same_as<std::string> string_type>
    [[nodiscard]] http_data_submit_result submit_data(http_stream_id stream_id, string_type&& bytes, http_stream_end end_stream = http_stream_end::keep_open) {
        return submit_data_owned(stream_id, outbound_bytes(std::move(bytes)), end_stream);
    }
    template <std::same_as<std::vector<std::byte>> bytes_vector_type>
    [[nodiscard]] http_data_submit_result submit_data(http_stream_id stream_id, bytes_vector_type&& bytes, http_stream_end end_stream = http_stream_end::keep_open) {
        return submit_data_owned(stream_id, outbound_bytes(std::move(bytes)), end_stream);
    }
    template <std::same_as<outbound_bytes> owned_bytes_type>
    [[nodiscard]] http_data_submit_result submit_data(http_stream_id stream_id, owned_bytes_type&& bytes, http_stream_end end_stream = http_stream_end::keep_open) {
        return submit_data_owned(stream_id, std::move(bytes), end_stream);
    }
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, std::string_view> && !std::same_as<std::remove_cvref_t<bytes_type>, std::vector<std::byte>> && !std::same_as<std::remove_cvref_t<bytes_type>, outbound_bytes> && std::convertible_to<bytes_type&&, byte_view>)
    [[nodiscard]] http_data_submit_result submit_data(http_stream_id stream_id, bytes_type&& bytes, http_stream_end end_stream = http_stream_end::keep_open) {
        return submit_data(stream_id, as_chars(byte_view(std::forward<bytes_type>(bytes))), end_stream);
    }
    [[nodiscard]] http_request_content_release_status release_request_content(http_stream_id stream_id) noexcept;
    [[nodiscard]] std::size_t unacknowledged_data_bytes(http_stream_id stream_id) const noexcept;
    [[nodiscard]] bool output_flushed(http_stream_id stream_id) const noexcept;
    [[nodiscard]] std::size_t available_output_bytes(http_stream_id stream_id) const noexcept;
    [[nodiscard]] http_finish_status finish_stream(http_stream_id stream_id);
    [[nodiscard]] http_finish_status finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers = {});

    [[nodiscard]] tl::expected<http_buffered_response_write_plan, http_response_head_error> submit_response_head(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] tl::expected<http_response_stream_commit_plan, http_response_head_error> submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent = http_response_trailer_intent::none, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] http_submit_status submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response);
    [[nodiscard]] http_finish_status finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers);

    [[nodiscard]] http_submit_status submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] websocket_handshake_validation_result validate_websocket_handshake(http_stream_id stream_id, const http_request& request, websocket_handshake_validation_options options = {}) const noexcept;
    [[nodiscard]] tl::expected<websocket_extended_connect_negotiation, http_response_head_error> submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options = {}, std::optional<std::time_t> generated_date = std::nullopt);

    [[nodiscard]] http3_transport_result read_datagram(std::span<const std::byte> payload) &;
    http3_transport_result read_datagram(std::span<const std::byte>) && = delete;
    template <detail::temporary_owning_contiguous_range<std::byte> bytes_type>
        requires(!std::same_as<std::remove_cvref_t<bytes_type>, borrowed_span<std::byte>>)
    http3_transport_result read_datagram(bytes_type&&) = delete;
    http3_transport_result read_datagram(std::initializer_list<std::byte>) = delete;
    [[nodiscard]] std::optional<http3_datagram_prefix> datagram_prefix(http_stream_id stream_id) const noexcept;
    [[nodiscard]] std::optional<http3_peer_settings> peer_settings() const noexcept;
    [[nodiscard]] bool header_block_in_progress() const noexcept;
    [[nodiscard]] std::uint64_t received_stream_progress() const noexcept;

    [[nodiscard]] http_submit_status submit_origin_advertisement(argument_list<std::string_view> origins);
    [[nodiscard]] http_submit_status submit_priority_update(http_stream_id stream_id, http_priority_fields fields);
    [[nodiscard]] std::optional<http_priority> stream_priority(http_stream_id stream_id) const noexcept;
    [[nodiscard]] http3_transport_status close_stream(http_stream_id stream_id, std::optional<http3_error_code> receive_error, std::optional<http3_error_code> send_error);
    [[nodiscard]] http_submit_status begin_drain();
    [[nodiscard]] http_submit_status finish_drain();
    [[nodiscard]] bool local_draining() const noexcept;
    [[nodiscard]] bool peer_draining() const noexcept;
    [[nodiscard]] bool draining() const noexcept;
    [[nodiscard]] bool drain_final() const noexcept;
    [[nodiscard]] bool drained() const noexcept;
    [[nodiscard]] std::optional<http3_error_code> connection_error() const noexcept;
    [[nodiscard]] std::size_t live_native_memory_bytes() const noexcept;

private:
    friend class http3_quic_connection;
    friend struct detail::http_multiplex_progress_access;
    [[nodiscard]] http_data_submit_result submit_data_owned(http_stream_id stream_id, outbound_bytes&& bytes, http_stream_end end_stream);
    [[nodiscard]] http_data_submit_result submit_data_impl(http_stream_id stream_id, byte_view bytes, outbound_bytes* owned_bytes, http_stream_end end_stream);
    void begin_packet_input() noexcept;
    void end_packet_input() noexcept;
    void mark_early_data(http_stream_id stream_id);
    void mark_progress_wake_all() noexcept;
    [[nodiscard]] bool can_send_datagram(http_stream_id stream_id) const noexcept;
    void remember_peer_settings(http3_peer_settings settings) noexcept;
    [[nodiscard]] bool events_pending() const noexcept;
    void rethrow_if_failed();
    class impl;
    http3_connection(http_connection_role role, const detail::http3_engine_options& options, std::uint64_t initial_client_stream_limit, detail::http_c_library_memory* shared_memory = nullptr);
    std::unique_ptr<impl> impl_;
};

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP3
