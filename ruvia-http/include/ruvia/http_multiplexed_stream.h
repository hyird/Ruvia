#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_content_plan.h"
#include "ruvia/http_request_expectation.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_head_error.h"

// The stream-level contract shared by http2_connection and http3_connection:
// one stream identifier type (http_stream_id), one request head view, one set
// of submission outcomes, one non-template concrete shape for every stream
// event both protocols publish, and the receive flow-control credit.
// Protocol-only enumerators are documented on the enumerator.
// Both engines name and implement their drain state identically:
// - local_draining(): this endpoint began its own drain (begin_drain() / finish_drain()).
// - peer_draining(): a valid peer GOAWAY arrived.
// - draining(): local_draining() || peer_draining().
// - drain_final(): the final local GOAWAY is queued (finish_drain(), client
//   begin_drain(), or HTTP/2 server round-trip completion) or a valid peer
//   GOAWAY arrived; no further peer stream will be admitted.
// - drained(): drain_final() and no tracked stream remains (HTTP/2: open
//   streams plus streams awaiting returned DATA credit; HTTP/3: open request
//   streams and, after local finish_drain(), nghttp3_conn_is_drained2()).
namespace ruvia {

#ifdef RUVIA_ENABLE_HTTP3
// HTTP/3 error codes (RFC 9114 §8.1), the QPACK codes (RFC 9204 §6) and
// H3_DATAGRAM_ERROR (RFC 9297 §5.2), carried by RESET_STREAM, STOP_SENDING
// and CONNECTION_CLOSE. A received code outside this list, including the
// reserved 0x1f * N + 0x21 values, keeps its exact value; RFC 9114 §9 makes
// an unknown code equivalent to H3_NO_ERROR.
enum class http3_error_code : std::uint64_t {
    no_error = 0x0100,
    general_protocol_error = 0x0101,
    internal_error = 0x0102,
    stream_creation_error = 0x0103,
    closed_critical_stream = 0x0104,
    frame_unexpected = 0x0105,
    frame_error = 0x0106,
    excessive_load = 0x0107,
    id_error = 0x0108,
    settings_error = 0x0109,
    missing_settings = 0x010a,
    request_rejected = 0x010b,
    request_cancelled = 0x010c,
    request_incomplete = 0x010d,
    message_error = 0x010e,
    connect_error = 0x010f,
    version_fallback = 0x0110,
    qpack_decompression_failed = 0x0200,
    qpack_encoder_stream_error = 0x0201,
    qpack_decoder_stream_error = 0x0202,
    datagram_error = 0x33,
};
#endif  // RUVIA_ENABLE_HTTP3

enum class http_connection_role : std::uint8_t {
    client,
    server,
};

// Head and control submissions. closed is an expected race with a reset
// stream or a failed connection; for a new request it also covers a
// connection that admits no further stream (a peer GOAWAY, or exhausted
// stream identifiers). invalid_state is a request the role or
// stream state cannot take and emits nothing. invalid_message is a message
// the protocol cannot carry or that exceeds a field section limit, returned
// so a caller forwarding peer data can answer it.
// peer_capability_unavailable: the peer's SETTINGS do not enable the feature.
enum class http_submit_status : std::uint8_t {
    accepted,
    closed,
    invalid_state,
    invalid_message,
    peer_capability_unavailable,
    // HTTP/3 only: the operation depends on peer SETTINGS that have not
    // arrived (RFC 9114 §7.2.4); retry after peer_settings() reports them.
    peer_settings_pending,
    // HTTP/3 only: submit_origin_advertisement() found the control stream's
    // output budget full; retry after acknowledgements free it.
    backpressured,
    // HTTP/2 only: submit_request_head() or submit_interim_response_head() on
    // a reserved push stream found no slot under the peer's
    // SETTINGS_MAX_CONCURRENT_STREAMS (RFC 9113 §5.1.2, §8.4.2); retry after a
    // local stream closes.
    peer_stream_limit_reached,
    // HTTP/2 only: submit_request_head() found the fixed local stream
    // capacity in use; retry after a request stream closes.
    local_stream_capacity_reached,
};

enum class http_finish_status : std::uint8_t {
    accepted,
    // The stream disappeared, was reset, or its send half was abandoned.
    closed,
    // The submitted DATA does not reach the declared Content-Length, or the
    // trailer section cannot be sent. Nothing changed; the stream stays open.
    invalid_message,
    // HTTP/2 only: an empty trailer section ends the stream with an empty DATA
    // frame, sent only with positive connection and stream send windows
    // (RFC 9113 §6.9). Nothing changed; retry after the window opens.
    backpressured,
};

// complete: the whole input was consumed (not that it reached the socket).
// backpressured: only consumed_bytes_ (possibly none) fit the send window or
// output budget; the caller keeps the rest and retries.
// closed: the stream is gone or its send half was abandoned.
// invalid_message: the input would exceed the declared Content-Length, or end
// the stream short of it. Nothing was consumed.
enum class http_data_submit_status : std::uint8_t {
    complete,
    backpressured,
    // Request content is held until 100 (Continue) or release_request_content().
    expectation_pending,
    closed,
    invalid_message,
};

// Only consumed_bytes_ were copied into serialized DATA; the unconsumed suffix
// stays caller-owned and no input view is retained.
struct http_data_submit_result final {
    std::size_t consumed_bytes_{0};
    http_data_submit_status status_{http_data_submit_status::complete};
};

namespace detail {

class http_received_data_target;

}  // namespace detail

// Receive flow-control credit (RFC 9113 §6.9, RFC 9000 §4.1) for the DATA
// payload of one event. A credit is linear and has one return path:
// destroying a still-valid token returns its exact byte count to the issuing
// connection without throwing, so a consumer holds it until the bytes are
// consumed. The token keeps its target alive and may outlive the connection;
// a return to a stream or connection that is already gone is dropped.
class http_received_data_credit final {
public:
    ~http_received_data_credit();
    http_received_data_credit(const http_received_data_credit&) = delete;
    http_received_data_credit& operator=(const http_received_data_credit&) = delete;
    http_received_data_credit(http_received_data_credit&& other) noexcept;
    http_received_data_credit& operator=(http_received_data_credit&&) = delete;
    // Combines credits of one stream of one connection without returning any
    // bytes. Success consumes other; an invalid or mismatched token throws
    // std::logic_error, a byte count overflow std::overflow_error.
    void merge(http_received_data_credit&& other);
    [[nodiscard]] bool valid() const noexcept {
        return target_ != nullptr && bytes_ != 0;
    }

private:
    friend class http_stream_data_event;
    http_received_data_credit(detail::http_received_data_target& target, http_stream_id stream_id, std::size_t bytes) noexcept;
    void swap(http_received_data_credit& other) noexcept;
    detail::http_received_data_target* target_{nullptr};
    http_stream_id stream_id_{0};
    std::size_t bytes_{0};
};

namespace detail {

struct http_stream_event_access;
struct http_multiplex_progress_access;
struct http_stream_request_head_access;
class binary_request_head_decoder;

}  // namespace detail

enum class http2_request_pseudo_header : std::uint8_t {
    method,
    scheme,
    authority,
    path,
    protocol,
};

struct http_stream_request_view final {
    std::string_view method_{};
    std::string_view scheme_{};
    std::string_view path_{};
    std::string_view authority_{};
    std::string_view protocol_{};
    // HTTP/2 (RFC 9113 §8.3): pseudo-header fields decoded on wire in order.
    // Empty for HTTP/3 and locally synthesized push requests.
    std::span<const http2_request_pseudo_header> pseudo_header_order_{};
};

struct http_stream_request_snapshot final {
    http_request_content_indication content_{http_request_content_indication::no_content};
    std::optional<std::uint64_t> declared_content_length_{};
    std::optional<http_priority_fields> priority_update_{};
    bool body_open_{false};
    bool connect_pending_{false};
    // Captured from initial HEADERS (including CONNECT); stays fixed as DATA arrives.
    bool initial_end_stream_{false};
};

// A validated HTTP/2 or HTTP/3 request head (RFC 9113 §8.3, RFC 9114 §4.3.1),
// published as a standalone value object with one contiguous text buffer
// and zero resident header state kept on the stream engine.
// References, views and the result of build_request() borrow this event.
// Moving or destroying the event ends those borrows; reacquire them from the
// moved-to event. Moving or destroying the connection does not affect them.
class http_stream_request_head_event final {
public:
    ~http_stream_request_head_event() = default;
    http_stream_request_head_event(const http_stream_request_head_event&) = delete;
    http_stream_request_head_event& operator=(const http_stream_request_head_event&) = delete;
    http_stream_request_head_event(http_stream_request_head_event&& other) noexcept;
    http_stream_request_head_event& operator=(http_stream_request_head_event&&) = delete;

    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] http_protocol_version protocol_version() const noexcept {
        return protocol_version_;
    }
    [[nodiscard]] std::string_view method() const& noexcept RUVIA_LIFETIMEBOUND {
        return method_;
    }
    std::string_view method() const&& = delete;
    [[nodiscard]] std::string_view scheme() const& noexcept RUVIA_LIFETIMEBOUND {
        return scheme_;
    }
    std::string_view scheme() const&& = delete;
    [[nodiscard]] std::string_view authority() const& noexcept RUVIA_LIFETIMEBOUND {
        return has_authority_ ? std::string_view(authority_) : host_value();
    }
    std::string_view authority() const&& = delete;
    [[nodiscard]] std::string_view path() const& noexcept RUVIA_LIFETIMEBOUND {
        return path_;
    }
    std::string_view path() const&& = delete;
    [[nodiscard]] std::string_view protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return protocol_;
    }
    std::string_view protocol() const&& = delete;
    // Extended CONNECT canonical :protocol token (empty when not extended CONNECT).
    [[nodiscard]] std::string_view connect_protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return http_canonical_extended_connect_protocol(protocol_);
    }
    std::string_view connect_protocol() const&& = delete;
    // CONNECT, with or without :protocol (RFC 9113 §8.5, RFC 9114 §4.4, RFC 9220).
    [[nodiscard]] bool connect() const noexcept {
        return known_method_ == http_known_method::connect;
    }
    [[nodiscard]] bool stream_ended() const noexcept {
        return snapshot_.initial_end_stream_;
    }
    [[nodiscard]] bool early_data() const noexcept {
        return early_data_;
    }
    [[nodiscard]] http_request_content_indication content() const noexcept {
        return snapshot_.content_;
    }
    [[nodiscard]] std::optional<std::uint64_t> declared_content_length() const noexcept {
        return snapshot_.declared_content_length_;
    }
    [[nodiscard]] std::optional<http_priority_fields> priority_update() const noexcept {
        return snapshot_.priority_update_;
    }
    [[nodiscard]] std::span<const http2_request_pseudo_header> pseudo_header_order() const& noexcept RUVIA_LIFETIMEBOUND {
        return {pseudo_header_order_.data(), pseudo_header_count_};
    }
    std::span<const http2_request_pseudo_header> pseudo_header_order() const&& = delete;
    [[nodiscard]] const http_stream_request_snapshot& snapshot() const& noexcept RUVIA_LIFETIMEBOUND {
        return snapshot_;
    }
    const http_stream_request_snapshot& snapshot() const&& = delete;
    [[nodiscard]] http_stream_request_view request_view() const& noexcept RUVIA_LIFETIMEBOUND;
    http_stream_request_view request_view() const&& = delete;

    // Views in the request borrow this head; it must outlive the request.
    [[nodiscard]] http_request build_request(borrowed_text body RUVIA_LIFETIMEBOUND = {}) const& RUVIA_LIFETIMEBOUND;
    http_request build_request(borrowed_text body = {}) const&& = delete;

    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, borrowed_text> && std::convertible_to<bytes_type&&, borrowed_bytes>)
    [[nodiscard]] http_request build_request(bytes_type&& body RUVIA_LIFETIMEBOUND) const& RUVIA_LIFETIMEBOUND {
        return build_request(borrowed_text(as_chars(borrowed_bytes(std::forward<bytes_type>(body)).view())));
    }
    template <typename bytes_type>
        requires(!std::convertible_to<bytes_type&&, borrowed_text> && std::convertible_to<bytes_type&&, borrowed_bytes>)
    http_request build_request(bytes_type&&) const&& = delete;

    [[nodiscard]] http_server_expectation_plan expectation_plan(http_unsupported_expectation_policy policy) const noexcept {
        return expectations_.server_plan(content(), policy);
    }

private:
    friend struct detail::http_stream_request_head_access;
    friend class detail::binary_request_head_decoder;

    http_stream_request_head_event() noexcept = default;
    [[nodiscard]] bool has_host() const noexcept {
        return host_index_ < headers_.size();
    }
    [[nodiscard]] std::string_view host_value() const noexcept {
        return has_host() ? headers_[host_index_].value() : std::string_view{};
    }

    http_stream_id stream_id_{0};
    std::string method_;
    std::string scheme_;
    std::string authority_;
    std::string path_;
    std::string protocol_;
    std::string cookie_;
    http_header_block headers_;
    std::uint16_t host_index_{static_cast<std::uint16_t>(max_http_header_fields)};
    std::array<http2_request_pseudo_header, 5> pseudo_header_order_{};
    std::uint8_t pseudo_header_count_{0};
    http_protocol_version protocol_version_{http_protocol_version::http2};
    http_stream_request_snapshot snapshot_{};
    http_request_expectations expectations_{};
    bool has_authority_{false};
    http_known_method known_method_{http_known_method::unknown};
    bool synthesize_host_{false};
    bool early_data_{false};
};

// The concrete stream events both http2_connection and http3_connection
// publish, uniformly carrying http_stream_id (std::uint64_t).

// Client: a 1xx response head. request_content_signal() is continue_ for the
// first 100 (Continue) of a request submitted with Expect: 100-continue.
class http_stream_informational_head_event final {
public:
    http_stream_informational_head_event(http_stream_informational_head_event&&) noexcept = default;
    http_stream_informational_head_event& operator=(http_stream_informational_head_event&&) = delete;
    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] const http_client_response_head& head() const& noexcept RUVIA_LIFETIMEBOUND {
        return head_;
    }
    const http_client_response_head& head() const&& = delete;
    [[nodiscard]] http_client_response_head take_head() && noexcept {
        return std::move(head_);
    }
    [[nodiscard]] std::optional<http_client_request_content_signal> request_content_signal() const noexcept {
        return signal_;
    }

private:
    friend struct detail::http_stream_event_access;
    http_stream_informational_head_event(http_stream_id stream_id, http_client_response_head head, std::optional<http_client_request_content_signal> signal) noexcept :
        stream_id_(stream_id),
        head_(std::move(head)),
        signal_(signal) {}
    http_stream_id stream_id_;
    http_client_response_head head_;
    std::optional<http_client_request_content_signal> signal_;
};

// Client: the final response head. Fields are validated regular fields; the
// raw three-digit status is retained (received_status()) and status() applies
// RFC 9110 §15 semantics (600..999 process as 500). request_content_signal()
// is exchange_complete when the final head arrived while request content
// still waited for 100 (Continue). stream_ended(): the HEADERS frame ended
// the stream, so no content or tunnel DATA follows this head. It is fixed
// when the head is published; a later frame that ends the stream never sets
// it.
class http_stream_response_head_event final {
public:
    http_stream_response_head_event(http_stream_response_head_event&&) noexcept = default;
    http_stream_response_head_event& operator=(http_stream_response_head_event&&) = delete;
    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] const http_client_response_head& head() const& noexcept RUVIA_LIFETIMEBOUND {
        return head_;
    }
    const http_client_response_head& head() const&& = delete;
    [[nodiscard]] http_client_response_head take_head() && noexcept {
        return std::move(head_);
    }
    [[nodiscard]] std::optional<http_client_request_content_signal> request_content_signal() const noexcept {
        return signal_;
    }
    [[nodiscard]] bool stream_ended() const noexcept {
        return stream_ended_;
    }

private:
    friend struct detail::http_stream_event_access;
    http_stream_response_head_event(http_stream_id stream_id, http_client_response_head head, std::optional<http_client_request_content_signal> signal, bool stream_ended) noexcept :
        stream_id_(stream_id),
        head_(std::move(head)),
        signal_(signal),
        stream_ended_(stream_ended) {}
    http_stream_id stream_id_;
    http_client_response_head head_;
    std::optional<http_client_request_content_signal> signal_;
    bool stream_ended_;
};

// What the DATA payload of an http_stream_data_event carries.
enum class http_stream_data_kind : std::uint8_t {
    // Content of a request or response message.
    message,
    // Bytes of a CONNECT tunnel, including optimistic DATA a server receives
    // before accepting or rejecting the tunnel.
    tunnel,
};

// DATA payload of one stream (message content or CONNECT tunnel bytes,
// distinguished by kind()). The bytes borrow the engine input that produced
// the event unless the engine was asked to copy them into the event
// (own_data_events_). The credit stays with the event until take_credit()
// hands it to the consumer.
// Move assignment returns the target's untaken credit.
class http_stream_data_event final {
public:
    http_stream_data_event(const http_stream_data_event&) = delete;
    http_stream_data_event& operator=(const http_stream_data_event&) = delete;
    http_stream_data_event(http_stream_data_event&& other) noexcept :
        stream_id_(other.stream_id_),
        kind_(other.kind_),
        payload_(std::exchange(other.payload_, byte_view{})),
        credit_(std::move(other.credit_)) {}
    http_stream_data_event& operator=(http_stream_data_event&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        payload_ = std::exchange(other.payload_, byte_view{});
        stream_id_ = other.stream_id_;
        kind_ = other.kind_;
        http_received_data_credit incoming(std::move(other.credit_));
        credit_.swap(incoming);
        return *this;
    }

    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] http_stream_data_kind kind() const noexcept {
        return kind_;
    }
    [[nodiscard]] bool owns_bytes() const noexcept {
        return std::holds_alternative<std::vector<std::byte>>(payload_);
    }
    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* borrowed = std::get_if<byte_view>(&payload_)) {
            return *borrowed;
        }
        return byte_view(std::get<std::vector<std::byte>>(payload_));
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
        const auto borrowed = std::get<byte_view>(payload_);
        payload_ = byte_view{};
        return std::vector<std::byte>(borrowed.begin(), borrowed.end());
    }
    [[nodiscard]] std::string take_text() && {
        const auto view = text();
        std::string copied(view);
        payload_ = byte_view{};
        return copied;
    }
    http_received_data_credit take_credit() & = delete;
    [[nodiscard]] http_received_data_credit take_credit() && noexcept {
        return std::move(credit_);
    }

private:
    friend struct detail::http_stream_event_access;
    using payload_type = std::variant<byte_view, std::vector<std::byte>>;
    http_stream_data_event(http_stream_id stream_id, http_stream_data_kind kind, byte_view payload, bool own_bytes, detail::http_received_data_target& target) :
        stream_id_(stream_id),
        kind_(kind),
        payload_(payload),
        credit_(target, stream_id, payload.size()) {
        // Bind the credit first so a failed owned copy returns it exactly once.
        if (own_bytes) {
            payload_.emplace<std::vector<std::byte>>(payload.begin(), payload.end());
        }
    }
    http_stream_id stream_id_;
    http_stream_data_kind kind_;
    payload_type payload_;
    http_received_data_credit credit_;
};

// Whether a completed message carried content semantics. metadata_only: a
// response whose Content-Length describes a representation it does not carry
// (a HEAD response, 204 or 304), so no content decoding applies.
enum class http_message_content_semantics : std::uint8_t {
    content,
    metadata_only,
};

// The peer ended its send half normally: the request or response content is
// complete. trailers() is the trailer section that preceded the end, empty
// when there was none, with lowercase field names (RFC 9113 §8.2.2, RFC 9114
// §4.2). A client receives validated fields with those RFC 9110 §6.5.1 forbids
// in response trailers already discarded; a server passes them to
// http_request_trailers::append_received(). The block borrows the event: it is
// invalidated when the event is moved or destroyed, or once take_trailers()
// moved the fields out.
class http_stream_message_end_event final {
public:
    http_stream_message_end_event(http_stream_message_end_event&&) noexcept = default;
    http_stream_message_end_event& operator=(http_stream_message_end_event&&) = delete;
    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] const http_header_block& trailers() const& noexcept RUVIA_LIFETIMEBOUND {
        return trailers_;
    }
    const http_header_block& trailers() const&& = delete;
    [[nodiscard]] http_header_block take_trailers() && noexcept {
        return std::move(trailers_);
    }
    [[nodiscard]] http_message_content_semantics content_semantics() const noexcept {
        return content_semantics_;
    }

private:
    friend struct detail::http_stream_event_access;
    http_stream_message_end_event(http_stream_id stream_id, http_header_block trailers, http_message_content_semantics content_semantics, http_field_section_budget trailer_budget = http_trailer_section_budget()) noexcept :
        stream_id_(stream_id),
        trailers_(std::move(trailers)),
        trailer_budget_(trailer_budget),
        content_semantics_(content_semantics) {}
    http_stream_id stream_id_;
    http_header_block trailers_;
    http_field_section_budget trailer_budget_{http_trailer_section_budget()};
    http_message_content_semantics content_semantics_;
};

// Peer ended the receive direction of a CONNECT tunnel cleanly (FIN/END_STREAM).
class http_stream_tunnel_end_event final {
public:
    http_stream_tunnel_end_event(const http_stream_tunnel_end_event&) noexcept = default;
    http_stream_tunnel_end_event& operator=(const http_stream_tunnel_end_event&) = delete;
    http_stream_tunnel_end_event(http_stream_tunnel_end_event&&) noexcept = default;
    http_stream_tunnel_end_event& operator=(http_stream_tunnel_end_event&&) = delete;

    [[nodiscard]] constexpr http_stream_id stream_id() const noexcept {
        return stream_id_;
    }

private:
    friend struct detail::http_stream_event_access;
    explicit constexpr http_stream_tunnel_end_event(http_stream_id stream_id) noexcept :
        stream_id_(stream_id) {}
    http_stream_id stream_id_;
};

// Which endpoint abandoned a stream.
enum class http_stream_close_source : std::uint8_t {
    // This endpoint: a stream error the engine detected or a local reset.
    local,
    // The peer reset or stopped the stream.
    peer,
    // HTTP/2 only: a peer GOAWAY excluded a server-initiated stream (RFC 9113 §6.8).
    peer_goaway,
};

// A stream terminated abnormally (reset / stop-sending / peer GOAWAY exclusion).
// Both HTTP/2 and HTTP/3 publish this event ONLY for abnormally terminated
// streams—never for a clean FIN/END_STREAM completion—and always supply both
// the wire protocol error_code() (which may be NO_ERROR / H3_NO_ERROR) and the
// initiating source(). No further event names the stream, and a stream reported
// as request-unprocessed publishes no stream_closed event.
class http_stream_closed_event final {
public:
    http_stream_closed_event(const http_stream_closed_event&) noexcept = default;
    http_stream_closed_event& operator=(const http_stream_closed_event&) = delete;
    http_stream_closed_event(http_stream_closed_event&&) noexcept = default;
    http_stream_closed_event& operator=(http_stream_closed_event&&) = delete;

    [[nodiscard]] constexpr http_protocol_version protocol() const noexcept {
        return protocol_;
    }
    [[nodiscard]] constexpr http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] constexpr std::uint64_t error_code() const noexcept {
        return error_code_;
    }
    [[nodiscard]] constexpr std::optional<http2_error_code> try_http2_error() const noexcept {
        if (protocol_ != http_protocol_version::http2 || error_code_ > static_cast<std::uint64_t>(http2_error_code::http11_required)) {
            return std::nullopt;
        }
        return static_cast<http2_error_code>(error_code_);
    }
#ifdef RUVIA_ENABLE_HTTP3
    [[nodiscard]] constexpr std::optional<http3_error_code> try_http3_error() const noexcept {
        if (protocol_ != http_protocol_version::http3) {
            return std::nullopt;
        }
        switch (error_code_) {
            case static_cast<std::uint64_t>(http3_error_code::datagram_error):
            case static_cast<std::uint64_t>(http3_error_code::no_error):
            case static_cast<std::uint64_t>(http3_error_code::general_protocol_error):
            case static_cast<std::uint64_t>(http3_error_code::internal_error):
            case static_cast<std::uint64_t>(http3_error_code::stream_creation_error):
            case static_cast<std::uint64_t>(http3_error_code::closed_critical_stream):
            case static_cast<std::uint64_t>(http3_error_code::frame_unexpected):
            case static_cast<std::uint64_t>(http3_error_code::frame_error):
            case static_cast<std::uint64_t>(http3_error_code::excessive_load):
            case static_cast<std::uint64_t>(http3_error_code::id_error):
            case static_cast<std::uint64_t>(http3_error_code::settings_error):
            case static_cast<std::uint64_t>(http3_error_code::missing_settings):
            case static_cast<std::uint64_t>(http3_error_code::request_rejected):
            case static_cast<std::uint64_t>(http3_error_code::request_cancelled):
            case static_cast<std::uint64_t>(http3_error_code::request_incomplete):
            case static_cast<std::uint64_t>(http3_error_code::message_error):
            case static_cast<std::uint64_t>(http3_error_code::connect_error):
            case static_cast<std::uint64_t>(http3_error_code::version_fallback):
            case static_cast<std::uint64_t>(http3_error_code::qpack_decompression_failed):
            case static_cast<std::uint64_t>(http3_error_code::qpack_encoder_stream_error):
            case static_cast<std::uint64_t>(http3_error_code::qpack_decoder_stream_error):
                return static_cast<http3_error_code>(error_code_);
            default:
                return std::nullopt;
        }
    }
#endif  // RUVIA_ENABLE_HTTP3
    [[nodiscard]] constexpr http_stream_close_source source() const noexcept {
        return source_;
    }

private:
    friend struct detail::http_stream_event_access;
    constexpr http_stream_closed_event(http_protocol_version protocol, http_stream_id stream_id, std::uint64_t error_code, http_stream_close_source source) noexcept :
        stream_id_(stream_id),
        error_code_(error_code),
        protocol_(protocol),
        source_(source) {}
    http_stream_id stream_id_;
    std::uint64_t error_code_;
    http_protocol_version protocol_;
    http_stream_close_source source_;
};

// Client only: a request stream this endpoint opened that the server did not
// process, so the request may be retried (RFC 9113 §8.7, RFC 9114 §4.1.1 and
// §5.2). Published only before any response head (including an informational
// head): after GOAWAY for an open request it excludes, or when the peer
// refuses the request (RST_STREAM(REFUSED_STREAM), H3_REQUEST_REJECTED).
// Refusing a stream does not close the connection. No further message or
// close event names a stream reported as unprocessed.
class http_stream_request_unprocessed_event final {
public:
    http_stream_request_unprocessed_event(const http_stream_request_unprocessed_event&) noexcept = default;
    http_stream_request_unprocessed_event& operator=(const http_stream_request_unprocessed_event&) = delete;
    http_stream_request_unprocessed_event(http_stream_request_unprocessed_event&&) noexcept = default;
    http_stream_request_unprocessed_event& operator=(http_stream_request_unprocessed_event&&) = delete;

    [[nodiscard]] constexpr http_stream_id stream_id() const noexcept {
        return stream_id_;
    }

private:
    friend struct detail::http_stream_event_access;
    explicit constexpr http_stream_request_unprocessed_event(http_stream_id stream_id) noexcept :
        stream_id_(stream_id) {}
    http_stream_id stream_id_;
};

struct http_origin_advertisement;

namespace detail {

// Shared accessors for stream events common to http2_event and http3_event.
template <typename derived_type>
class http_stream_event_accessors {
public:
    [[nodiscard]] http_stream_informational_head_event* informational_head() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_informational_head_event>(&self().value_);
    }
    [[nodiscard]] const http_stream_informational_head_event* informational_head() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_informational_head_event>(&self().value_);
    }
    const http_stream_informational_head_event* informational_head() const&& = delete;

    [[nodiscard]] http_stream_request_head_event* request_head() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_request_head_event>(&self().value_);
    }
    [[nodiscard]] const http_stream_request_head_event* request_head() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_request_head_event>(&self().value_);
    }
    const http_stream_request_head_event* request_head() const&& = delete;

    [[nodiscard]] http_stream_response_head_event* response_head() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_response_head_event>(&self().value_);
    }
    [[nodiscard]] const http_stream_response_head_event* response_head() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_response_head_event>(&self().value_);
    }
    const http_stream_response_head_event* response_head() const&& = delete;

    [[nodiscard]] http_stream_data_event* data() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_data_event>(&self().value_);
    }
    [[nodiscard]] const http_stream_data_event* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_data_event>(&self().value_);
    }
    const http_stream_data_event* data() const&& = delete;

    [[nodiscard]] http_stream_message_end_event* message_end() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_message_end_event>(&self().value_);
    }
    [[nodiscard]] const http_stream_message_end_event* message_end() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_message_end_event>(&self().value_);
    }
    const http_stream_message_end_event* message_end() const&& = delete;

    [[nodiscard]] const http_stream_tunnel_end_event* tunnel_end() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_tunnel_end_event>(&self().value_);
    }
    const http_stream_tunnel_end_event* tunnel_end() const&& = delete;

    [[nodiscard]] const http_stream_closed_event* stream_closed() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_closed_event>(&self().value_);
    }
    const http_stream_closed_event* stream_closed() const&& = delete;

    [[nodiscard]] const http_stream_request_unprocessed_event* request_unprocessed() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_stream_request_unprocessed_event>(&self().value_);
    }
    const http_stream_request_unprocessed_event* request_unprocessed() const&& = delete;

    [[nodiscard]] http_origin_advertisement* origin_advertisement() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_origin_advertisement>(&self().value_);
    }
    [[nodiscard]] const http_origin_advertisement* origin_advertisement() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<http_origin_advertisement>(&self().value_);
    }
    const http_origin_advertisement* origin_advertisement() const&& = delete;

protected:
    http_stream_event_accessors() noexcept = default;
    http_stream_event_accessors(const http_stream_event_accessors&) = default;
    http_stream_event_accessors(http_stream_event_accessors&&) noexcept = default;
    http_stream_event_accessors& operator=(const http_stream_event_accessors&) = default;
    http_stream_event_accessors& operator=(http_stream_event_accessors&&) noexcept = default;
    ~http_stream_event_accessors() = default;

private:
    [[nodiscard]] derived_type& self() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& self() const noexcept {
        return static_cast<const derived_type&>(*this);
    }
};

}  // namespace detail

}  // namespace ruvia
