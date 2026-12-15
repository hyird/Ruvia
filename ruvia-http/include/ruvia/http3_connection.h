#pragma once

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
#include "ruvia/websocket_handshake.h"

namespace ruvia {

class http3_quic_connection;
class http_codec_memory;

namespace detail {
class http_c_library_memory;
struct http3_engine_options;
}  // namespace detail

// Codec input and output driven by the QUIC owner: read_stream(),
// read_datagram(), peek_output() and the stream bookkeeping calls.
// would_block: no output is ready. events_pending: the input waits until
// next_event() has drained the previous input's events. closed: the
// connection already failed, or the stream is gone. invalid_state: the call
// does not fit the role, the stream or the bound control streams.
// protocol_error: this call failed the connection; connection_error() then
// carries the code for CONNECTION_CLOSE.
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
    // Set with protocol_error, and with closed after a connection error: the
    // HTTP/3 code for the QUIC CONNECTION_CLOSE.
    std::optional<http3_error_code> error_code_{};
    // read_stream(): framing and QPACK bytes the codec consumed itself, which
    // the QUIC owner returns at once as receive flow credit (RFC 9000 §4.1).
    // DATA payload returns through http_received_data_credit instead.
    std::size_t credit_bytes_{0};
};

// Stream events shared with http2_connection (http_multiplexed_stream.h):
// - http_stream_data_event owns its bytes with own_data_events_ or when
//   QPACK releases buffered DATA, and otherwise borrows the read_stream() input.
//   A CONNECT tunnel's bytes carry http_stream_data_kind::tunnel and its
//   receive direction ends with http_stream_tunnel_end_event.
// - A server receives decoded regular trailer fields in
//   http_stream_message_end_event (nghttp3 rejects pseudo-header fields in a
//   trailer section, RFC 9114 §4.3).
// - http_stream_closed_event is published ONLY when QUIC retired the stream
//   abnormally (with an application error code on either half), never on a
//   clean FIN+FIN close or after http_stream_request_unprocessed_event.
// - http_stream_request_unprocessed_event is followed only by the local
//   H3_REQUEST_CANCELLED transport actions for whichever direction of the
//   stream is still open.

enum class http3_transport_action : std::uint8_t {
    stop_sending,
    reset_stream,
};

enum class http3_transport_action_origin : std::uint8_t {
    // The codec asks the QUIC owner to send this frame; http3_quic_connection
    // does so before it publishes the event.
    local,
    // The peer's frame, already applied to the codec; never echo it.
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

// Stream bytes nghttp3 consumed on its own after read_stream() returned:
// framing and QPACK input released once a blocked field section decoded, and
// DATA the codec discarded (nghttp3 deferred_consume semantics). No consumer
// ever holds them, so the QUIC owner returns them at once, exactly like
// http3_transport_result::credit_bytes_, rather than as a credit.
// http3_quic_connection applies them itself and never publishes this event.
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

// The peer sent GOAWAY (RFC 9114 §5.2). For a client, id() is the first
// request stream the server will not process; for a server, the first push
// ID the client will not accept. nullopt represents the role's maximum
// identifier: 2^62-4 for request streams or 2^62-1 for pushes.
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

// An HTTP/3 Datagram (RFC 9297 §2.1) for a request stream whose head this
// codec decoded; bytes() follows the Quarter Stream ID. With
// own_data_events_ disabled, payload borrows the read_datagram() input;
// otherwise it owns its bytes.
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
    // Use the vector's footprint for short packets. A view into the event
    // itself would dangle as soon as the queue moves it.
    static constexpr std::size_t inline_capacity = sizeof(std::vector<std::byte>) - sizeof(std::uint8_t);
    struct inline_payload final {
        std::array<std::byte, inline_capacity> bytes_{};
        std::uint8_t size_{};
    };

    http3_datagram_event(http_stream_id stream_id, byte_view payload, bool own_bytes);
    http_stream_id stream_id_;
    std::variant<std::vector<std::byte>, inline_payload, byte_view> payload_;
};

// One codec event. Exactly one accessor returns non-null.
class http3_event final {
public:
    http3_event(const http3_event&) = delete;
    http3_event& operator=(const http3_event&) = delete;
    http3_event(http3_event&&) noexcept = default;
    http3_event& operator=(http3_event&&) = delete;

    [[nodiscard]] http_stream_request_head_event* request_head() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_request_head_event>(&value_);
    }
    [[nodiscard]] const http_stream_request_head_event* request_head() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_request_head_event>(&value_);
    }
    const http_stream_request_head_event* request_head() const&& = delete;
    [[nodiscard]] http_stream_informational_head_event* informational_head() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_informational_head_event>(&value_);
    }
    [[nodiscard]] const http_stream_informational_head_event* informational_head() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_informational_head_event>(&value_);
    }
    const http_stream_informational_head_event* informational_head() const&& = delete;
    [[nodiscard]] http_stream_response_head_event* response_head() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_response_head_event>(&value_);
    }
    [[nodiscard]] const http_stream_response_head_event* response_head() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_response_head_event>(&value_);
    }
    const http_stream_response_head_event* response_head() const&& = delete;
    [[nodiscard]] http_stream_data_event* data() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_data_event>(&value_);
    }
    [[nodiscard]] const http_stream_data_event* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_data_event>(&value_);
    }
    const http_stream_data_event* data() const&& = delete;
    [[nodiscard]] http_stream_message_end_event* message_end() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_message_end_event>(&value_);
    }
    [[nodiscard]] const http_stream_message_end_event* message_end() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_message_end_event>(&value_);
    }
    const http_stream_message_end_event* message_end() const&& = delete;
    [[nodiscard]] const http_stream_tunnel_end_event* tunnel_end() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_tunnel_end_event>(&value_);
    }
    const http_stream_tunnel_end_event* tunnel_end() const&& = delete;
    [[nodiscard]] const http3_transport_action_event* transport_action() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http3_transport_action_event>(&value_);
    }
    const http3_transport_action_event* transport_action() const&& = delete;
    [[nodiscard]] const http3_deferred_consume_event* deferred_consume() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http3_deferred_consume_event>(&value_);
    }
    const http3_deferred_consume_event* deferred_consume() const&& = delete;
    [[nodiscard]] const http_stream_closed_event* stream_closed() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_closed_event>(&value_);
    }
    const http_stream_closed_event* stream_closed() const&& = delete;
    [[nodiscard]] const http_stream_request_unprocessed_event* request_unprocessed() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_request_unprocessed_event>(&value_);
    }
    const http_stream_request_unprocessed_event* request_unprocessed() const&& = delete;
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
    [[nodiscard]] http_origin_advertisement* origin_advertisement() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_origin_advertisement>(&value_);
    }
    [[nodiscard]] const http_origin_advertisement* origin_advertisement() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_origin_advertisement>(&value_);
    }
    const http_origin_advertisement* origin_advertisement() const&& = delete;

private:
    friend class http3_connection;
    using value_type = std::variant<http_stream_request_head_event, http_stream_informational_head_event, http_stream_response_head_event, http_stream_data_event, http_stream_message_end_event, http_stream_tunnel_end_event, http3_transport_action_event, http3_deferred_consume_event, http_stream_closed_event, http_stream_request_unprocessed_event, http3_goaway_event, http3_datagram_event, http_origin_advertisement>;
    template <typename event_type>
        requires(!std::same_as<std::remove_cvref_t<event_type>, http3_event>)
    explicit http3_event(event_type&& event) noexcept(std::is_nothrow_constructible_v<value_type, event_type&&>) :
        value_(std::forward<event_type>(event)) {}
    value_type value_;
};

// The SETTINGS the peer sent (RFC 9114 §7.2.4) that select optional features.
struct http3_peer_settings final {
    // SETTINGS_ENABLE_CONNECT_PROTOCOL (RFC 9220 §3).
    bool enable_connect_protocol_{false};
    // SETTINGS_H3_DATAGRAM (RFC 9297 §2.1.1).
    bool h3_datagram_{false};
    std::uint64_t max_field_section_size_{UINT64_MAX};
    std::uint64_t qpack_max_dtable_capacity_{0};
    std::uint64_t qpack_blocked_streams_{0};
};

// The Quarter Stream ID that prefixes every HTTP/3 Datagram of one request
// stream (RFC 9297 §2.1), as a QUIC variable-length integer.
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

// Receives returned DATA credit: the application consumed `bytes` of
// `stream_id`'s payload, so the QUIC owner may extend the stream and
// connection receive windows by that amount (RFC 9000 §4.1). Called
// synchronously while a credit is destroyed; it must not throw or re-enter
// the codec.
using http3_received_data_credit_sink = void (*)(void* context, http_stream_id stream_id, std::size_t bytes) noexcept;

struct http3_server_options final {
    std::uint64_t max_field_section_size_{64 * 1024};
    std::size_t max_concurrent_streams_{100};
    std::uint64_t qpack_max_dtable_capacity_{4096};
    std::uint64_t qpack_blocked_streams_{16};
    // Upper bound on DATA payload one stream holds between submit_data() and
    // the peer's acknowledgement. submit_data() accepts only what fits, so a
    // stalled peer cannot make the codec queue unbounded output.
    std::size_t max_stream_output_bytes_{256 * 1024};
    // Server SETTINGS_ENABLE_CONNECT_PROTOCOL (RFC 9220 §3). Without it a
    // :protocol pseudo-header is a malformed request.
    bool enable_connect_protocol_{false};
    // SETTINGS_H3_DATAGRAM (RFC 9297 §2.1.1): read_datagram() accepts HTTP/3
    // Datagrams. The QUIC owner must also advertise a nonzero
    // max_datagram_frame_size transport parameter (http3_quic_connection
    // does so whenever this is set).
    bool enable_h3_datagram_{false};
    // Copies DATA into event-owned storage.
    bool own_data_events_{false};
    // Serialized origins (RFC 9412 §2) sent in an ORIGIN frame on the control
    // stream immediately after SETTINGS.
    borrowed_span<std::string_view> origins_{};
    // Where returned DATA credit goes; without a sink it is dropped.
    http3_received_data_credit_sink received_data_credit_sink_{nullptr};
    void* received_data_credit_context_{nullptr};
    // Independent synchronous wire and QPACK observations.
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

// HTTP/3 stream codec. QUIC owns stream identifiers, retransmission, flow
// control and packet I/O; this class owns QPACK and HTTP/3 control/request
// streams through nghttp3. With own_data_events_ disabled, input DATA views
// remain valid until next_event() has drained every event from the
// corresponding read_stream() call.
// A server validates every received request head (see http_stream_request_head_event)
// and a client every response head and trailer section; a malformed message
// is a stream error of type H3_MESSAGE_ERROR (RFC 9114 §4.1.2), which the
// codec answers with local STOP_SENDING and RESET_STREAM transport actions.
// After that no message event names the stream.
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

    // Bind three locally opened unidirectional QUIC streams exactly once.
    [[nodiscard]] http3_transport_status bind_control_streams(http_stream_id control_stream_id, http_stream_id qpack_encoder_stream_id, http_stream_id qpack_decoder_stream_id);

    // ts_nanoseconds uses one monotonic clock and never decreases.
    [[nodiscard]] http3_transport_result read_stream(http_stream_id stream_id, std::span<const std::byte> bytes, http_stream_end end_stream, std::uint64_t ts_nanoseconds) &;
    http3_transport_result read_stream(http_stream_id, std::span<const std::byte>, http_stream_end, std::uint64_t) && = delete;
    template <detail::temporary_owning_contiguous_range<std::byte> bytes_type>
        requires(!std::same_as<std::remove_cvref_t<bytes_type>, borrowed_span<std::byte>>)
    http3_transport_result read_stream(http_stream_id, bytes_type&&, http_stream_end, std::uint64_t) = delete;
    http3_transport_result read_stream(http_stream_id, std::initializer_list<std::byte>, http_stream_end, std::uint64_t) = delete;
    // Transport actions tell local commands (execute them) from peer
    // notifications (already applied) by http3_transport_action_event::origin().
    [[nodiscard]] std::optional<http3_event> next_event() &;
    std::optional<http3_event> next_event() && = delete;

    // Borrows at most max_bytes of one HTTP/3 stream without advancing
    // nghttp3. The buffers remain valid through commit_output() and QUIC keeps
    // the underlying bytes alive until acknowledge_output().
    // QUIC reports exactly the accepted prefix of the latest successful
    // peek_output() through commit_output(). A mismatched commit or an ACK of
    // bytes not yet committed returns invalid_state without advancing offsets.
    // commit_output() and acknowledge_output() rethrow a callback failure or
    // std::bad_alloc after poisoning the connection with internal_error.
    [[nodiscard]] http3_transport_result peek_output(std::size_t max_bytes, http3_stream_output& output);
    [[nodiscard]] http3_transport_status commit_output(http_stream_id stream_id, std::size_t bytes);
    [[nodiscard]] http3_transport_status acknowledge_output(http_stream_id stream_id, std::uint64_t bytes);
    // Suspend scheduling a local send half when QUIC stream credit is
    // exhausted; unblock after QUIC grants credit. Neither changes credit,
    // commits bytes nor resumes an application body source.
    // Both return closed after a connection error. unblock_stream() rethrows
    // a callback failure or std::bad_alloc after poisoning the connection
    // with internal_error.
    [[nodiscard]] http3_transport_status block_stream(http_stream_id stream_id) noexcept;
    [[nodiscard]] http3_transport_status unblock_stream(http_stream_id stream_id);

    // Report termination of the local receive/send half, respectively.
    // With the peer's error code, publish a RESET_STREAM/STOP_SENDING
    // notification (http3_transport_action_origin::peer); a client turns
    // H3_REQUEST_REJECTED before any response head into
    // http_stream_request_unprocessed_event instead. nullopt applies a local
    // termination without publishing a notification.
    // These calls do not send QUIC frames or close the opposite half;
    // the driver still reports final retirement through close_stream().
    // Both return closed after a connection error and protocol_error on
    // termination of a critical stream; connection_error() carries its HTTP/3
    // code. Both rethrow a callback failure or std::bad_alloc
    // after poisoning the connection with internal_error.
    [[nodiscard]] http3_transport_status shutdown_stream_read(http_stream_id stream_id, std::optional<http3_error_code> peer_error = std::nullopt);
    [[nodiscard]] http3_transport_status shutdown_stream_write(http_stream_id stream_id, std::optional<http3_error_code> peer_error = std::nullopt);
    // Server only: absolute cumulative client-initiated bidirectional stream
    // limit granted by QUIC, not an increment or concurrent-stream count.
    // The transport supplies monotonically increasing limits; client is a no-op.
    void set_max_client_streams_bidi(std::uint64_t max_streams) noexcept;

    // Opens the request on a client-initiated bidirectional stream whose
    // identifier QUIC allocated. The head's kind() selects the request (RFC
    // 9114 §4.3.1, §4.4, RFC 9220): a regular request needs scheme_ and
    // target_ (authority_ may be absent), CONNECT only authority_, Extended
    // CONNECT protocol_, scheme_, authority_ and target_; content_ and
    // expectation_ belong to a regular request. Each head is validated as a
    // whole, against the local and known peer field section limits, before
    // anything is published; the core owns the framing fields. A head that
    // leaves the stream open installs a pull source that submit_data() and
    // the finishing calls resume without retaining caller views.
    // closed: the connection failed or is draining.
    // invalid_state: not a client, not a client bidirectional stream, or a
    // head was already submitted on it. invalid_message: the request cannot
    // be sent as HTTP/3. Extended CONNECT returns peer_settings_pending
    // before the peer SETTINGS (or 0-RTT remembered ones) are known and
    // peer_capability_unavailable when they do not enable it.
    [[nodiscard]] http_submit_status submit_request_head(http_stream_id stream_id, const http_request_head_view& request);
    // RFC 9220 Extended CONNECT with :protocol websocket: submit_request_head()
    // for the negotiation's Sec-WebSocket-* request fields followed by the
    // application headers. Validate the final head with
    // validate_extended_connect_websocket_client_response().
    [[nodiscard]] http_submit_status submit_websocket_request_head(http_stream_id stream_id, const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers = {}, http_request_field_source source = http_request_field_source::generated);
    // Copies the prefix that fits the stream's output budget; empty input is
    // complete without effect. A stream whose head declared a content length
    // returns invalid_message for DATA beyond it before copying anything.
    // Submitting to a tracked stream whose content is not open (no head, a
    // head that ended the stream, or content already finished) throws
    // std::logic_error. A stream that is gone or reset returns closed.
    // A final response that cancels an upload waiting for 100 Continue
    // makes its DATA and finishing calls return closed.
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
    // DATA payload submit_data() accepted on the stream that the peer has
    // not acknowledged yet (acknowledge_output()); it stays charged to
    // max_stream_output_bytes_ until then, whether or not QUIC already sent it.
    [[nodiscard]] std::size_t unacknowledged_data_bytes(http_stream_id stream_id) const noexcept;
    // 当前排队的 HEADERS/DATA/尾部已全部交给 QUIC；不表示对端已确认，
    // 也不表示之后不能继续提交正文。已移除的流返回 true。
    [[nodiscard]] bool output_flushed(http_stream_id stream_id) const noexcept;
    // Remaining DATA capacity; unavailable and ended streams have no capacity.
    [[nodiscard]] std::size_t available_output_bytes(http_stream_id stream_id) const noexcept;
    // The finishing calls throw std::logic_error, like submit_data(), for
    // content that is not open. finish_stream() ends the content of either
    // role, including a tunnel.
    [[nodiscard]] http_finish_status finish_stream(http_stream_id stream_id);
    // Client: ends the request content, with a trailer section when
    // `trailers` is nonempty. Trailer fields must be valid fields a sender may
    // place in request trailers (RFC 9110 §6.5.1) within the field section
    // limits.
    [[nodiscard]] http_finish_status finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers = {});

    // Server response mapping (RFC 9114 §4.1-§4.3). The final head carries
    // :status, the response fields with lowercase names (§4.2), a generated
    // Date when the response has none, and the Content-Length the plan
    // derives; connection-specific fields are rejected. A head whose plan
    // sends content leaves the stream open for submit_data(), whose total
    // must equal the planned length before finish_stream().
    [[nodiscard]] tl::expected<http_buffered_response_write_plan, http_response_head_error> submit_response_head(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date = std::nullopt);
    // Streaming final head: an application Content-Length becomes the exact
    // content total; otherwise the content is unbounded. A body-suppressed
    // response (HEAD request, 204, 304) ends the stream with its head; the
    // request method is the one the stream received.
    [[nodiscard]] tl::expected<http_response_stream_commit_plan, http_response_head_error> submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent = http_response_trailer_intent::none, std::optional<std::time_t> generated_date = std::nullopt);
    // A 1xx response before the final head (RFC 9114 §4.1). invalid_message:
    // the field section exceeds the local or peer field section limit.
    [[nodiscard]] http_submit_status submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response);
    // Ends a streaming response: an empty section ends the content, any other
    // section is sent as the trailing HEADERS frame. Rules as finish_stream().
    [[nodiscard]] http_finish_status finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers);

    // Accepts a CONNECT (RFC 9114 §4.4) or extended CONNECT (RFC 9220)
    // request with a 2xx head that frames no content (no Content-Length, no
    // Transfer-Encoding, no body). The stream then stays open in both
    // directions and carries the tunnel bytes as DATA (submit_data(),
    // finish_stream()). Any other answer takes submit_response_head().
    // invalid_state: the stream did not receive a CONNECT head or already
    // answered it; invalid_message: the head cannot accept a tunnel.
    [[nodiscard]] http_submit_status submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date = std::nullopt);
    // Validates an RFC 9220 Extended CONNECT WebSocket bootstrap: the stream
    // received a CONNECT head with :protocol websocket that left the stream
    // open and declared no content, and `request` carries acceptable
    // Sec-WebSocket-* fields. The request must remain alive for the duration
    // of the call.
    [[nodiscard]] websocket_handshake_validation_result validate_websocket_handshake(http_stream_id stream_id, const http_request& request, websocket_handshake_validation_options options = {}) const noexcept;
    // Accepts an RFC 9220 WebSocket bootstrap that
    // validate_websocket_handshake() accepted: the 200 head carries the
    // negotiated subprotocol and permessage-deflate parameters, and the
    // stream continues as a tunnel like submit_connect_response_head().
    [[nodiscard]] tl::expected<websocket_extended_connect_negotiation, http_response_head_error> submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options = {}, std::optional<std::time_t> generated_date = std::nullopt);

    // One QUIC DATAGRAM frame payload (RFC 9221) carrying an HTTP/3 Datagram.
    // A datagram for a stream whose head was not decoded, or that closed, is
    // dropped (RFC 9297 §2.1); a malformed one, or any while
    // enable_h3_datagram_ is off, is a connection error of type
    // H3_DATAGRAM_ERROR.
    [[nodiscard]] http3_transport_result read_datagram(std::span<const std::byte> payload) &;
    http3_transport_result read_datagram(std::span<const std::byte>) && = delete;
    template <detail::temporary_owning_contiguous_range<std::byte> bytes_type>
        requires(!std::same_as<std::remove_cvref_t<bytes_type>, borrowed_span<std::byte>>)
    http3_transport_result read_datagram(bytes_type&&) = delete;
    http3_transport_result read_datagram(std::initializer_list<std::byte>) = delete;
    // The prefix of HTTP/3 Datagrams on `stream_id`, or nullopt unless both
    // endpoints enabled them (RFC 9297 §2.1.1) and the stream is a
    // client-initiated bidirectional stream this codec still tracks.
    [[nodiscard]] std::optional<http3_datagram_prefix> datagram_prefix(http_stream_id stream_id) const noexcept;
    // nullopt until the peer's SETTINGS frame arrived.
    [[nodiscard]] std::optional<http3_peer_settings> peer_settings() const noexcept;
    [[nodiscard]] bool header_block_in_progress() const noexcept;
    [[nodiscard]] std::uint64_t received_stream_progress() const noexcept;

    // Server only: queues an RFC 9412 ORIGIN frame on the bound control stream.
    [[nodiscard]] http_submit_status submit_origin_advertisement(argument_list<std::string_view> origins);
    // Client only: queues an RFC 9218 PRIORITY_UPDATE frame on the bound
    // control stream for an open client-initiated bidirectional request stream.
    [[nodiscard]] http_submit_status submit_priority_update(http_stream_id stream_id, http_priority_fields fields);
    // Server only: the current RFC 9218 priority of an open request stream.
    [[nodiscard]] std::optional<http_priority> stream_priority(http_stream_id stream_id) const noexcept;
    // Final retirement of a QUIC stream, with the application error codes of
    // the RESET_STREAM/STOP_SENDING that ended either half, if any. Rethrows a
    // callback failure or std::bad_alloc after poisoning the connection with
    // internal_error.
    [[nodiscard]] http3_transport_status close_stream(http_stream_id stream_id, std::optional<http3_error_code> receive_error, std::optional<http3_error_code> send_error);
    // Graceful shutdown (RFC 9114 §5.2): on a server, begin_drain() sends the
    // shutdown-notice GOAWAY that still admits in-flight requests and
    // finish_drain() sends the final GOAWAY naming the first unprocessed
    // request stream. A client (or a server that already received a peer
    // GOAWAY) moves directly to the final GOAWAY on begin_drain(). Both return
    // closed after a connection error, and rethrow a callback failure or
    // std::bad_alloc after poisoning the connection with internal_error.
    // Local drain requires bound control streams.
    [[nodiscard]] http_submit_status begin_drain();
    [[nodiscard]] http_submit_status finish_drain();
    // True once this endpoint began its own drain (begin_drain() / finish_drain()).
    [[nodiscard]] bool local_draining() const noexcept;
    // True once a valid peer GOAWAY arrived.
    [[nodiscard]] bool peer_draining() const noexcept;
    // True from an accepted begin_drain() or finish_drain(), or a peer GOAWAY,
    // on (local_draining() || peer_draining()).
    [[nodiscard]] bool draining() const noexcept;
    // True once this endpoint's final GOAWAY was queued (finish_drain() or
    // client begin_drain()), or a valid peer GOAWAY arrived.
    [[nodiscard]] bool drain_final() const noexcept;
    // drain_final() and no tracked request stream remains. A server also
    // requires its final GOAWAY and queued control frames, including ORIGIN,
    // to have been accepted by QUIC, but does not wait for acknowledgements.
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
    void remember_peer_settings(http3_peer_settings settings) noexcept;
    [[nodiscard]] bool events_pending() const noexcept;
    void rethrow_if_failed();
    class impl;
    http3_connection(http_connection_role role, const detail::http3_engine_options& options, std::uint64_t initial_client_stream_limit, detail::http_c_library_memory* shared_memory = nullptr);
    std::unique_ptr<impl> impl_;
};

// Collects HTTP/3 frame and QPACK field observations up to the end of the
// client's first request header block and builds a deterministic HTTP/3
// fingerprint string: "CONTROL_FRAMES|FIRST_STREAM_ID|PSEUDO_HEADER_ORDER".
class http3_fingerprint_collector final {
public:
    explicit http3_fingerprint_collector(http_fingerprint_options options = {}) noexcept;

    void observe_frame(const http3_frame_metadata& frame) noexcept;
    void observe_field(const http3_field_metadata& field) noexcept;
    void reset() noexcept;

    static void on_frame(void* context, const http3_frame_metadata& frame) noexcept {
        static_cast<http3_fingerprint_collector*>(context)->observe_frame(frame);
    }
    static void on_field(void* context, const http3_field_metadata& field) noexcept {
        static_cast<http3_fingerprint_collector*>(context)->observe_field(field);
    }

    [[nodiscard]] constexpr bool complete() const noexcept {
        return phase_ == phase::complete;
    }
    [[nodiscard]] constexpr bool failed() const noexcept {
        return phase_ == phase::failed;
    }
    [[nodiscard]] std::string_view fingerprint() const& noexcept RUVIA_LIFETIMEBOUND {
        return phase_ == phase::complete ? std::string_view(fingerprint_) : std::string_view{};
    }
    std::string_view fingerprint() const&& = delete;
    [[nodiscard]] std::string take_fingerprint() && noexcept {
        return phase_ == phase::complete ? std::exchange(fingerprint_, {}) : std::string{};
    }

private:
    enum class phase : std::uint8_t {
        collecting,
        complete,
        failed,
    };

    std::string control_frames_;
    std::string pseudo_headers_;
    std::string fingerprint_;
    std::size_t max_frames_{32};
    std::size_t max_bytes_{16384};
    std::size_t frames_seen_{0};
    std::size_t bytes_seen_{0};
    std::optional<http_stream_id> first_request_stream_id_{};
    bool saw_regular_header_{false};
    phase phase_{phase::collecting};
};
}  // namespace ruvia
