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

class http2_connection;
class http3_connection;
class http_stream_message_end_event;

using http_stream_id = std::uint64_t;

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
    // HTTP/2 only: submit_request_head() found no slot under the peer's
    // SETTINGS_MAX_CONCURRENT_STREAMS (RFC 9113 §5.1.2); retry after a
    // request stream closes.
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

// Failure alternative of every value-carrying response-head submission.
enum class http_response_head_error : std::uint8_t {
    // The stream no longer exists or the connection failed.
    closed,
    // A final head was already submitted, or the role or stream cannot take it.
    invalid_state,
    // The response cannot be represented (connection-specific fields, a
    // non-final status, an invalid Content-Length or Transfer-Encoding).
    invalid_message,
    // The write plan does not describe this response.
    response_plan_mismatch,
    // HTTP/2 only: a pushed stream found no slot under the peer's
    // SETTINGS_MAX_CONCURRENT_STREAMS (RFC 9113 §8.4).
    peer_stream_limit_reached,
};

// Observation budget of the HTTP/2 and HTTP/3 fingerprint collectors: a
// collector fails once it has seen more frames, or more frame and field
// bytes, before the first request header block completes.
struct http_fingerprint_options final {
    std::size_t max_frames_{32};
    std::size_t max_bytes_{16384};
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

// Stream events are produced by the stream engines only.
struct http_stream_event_access final {
    template <typename event_type, typename... argument_types>
    [[nodiscard]] static event_type make(argument_types&&... arguments) {
        return event_type(std::forward<argument_types>(arguments)...);
    }
    [[nodiscard]] static const http_field_section_budget& trailer_budget(const http_stream_message_end_event& event) noexcept;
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
    [[nodiscard]] static http_multiplex_progress_view peek(const http2_connection& connection RUVIA_LIFETIMEBOUND) noexcept;
    [[nodiscard]] static http_multiplex_progress_view peek(const http3_connection& connection RUVIA_LIFETIMEBOUND) noexcept;
    [[nodiscard]] static std::span<const http_stream_id> dirty_streams(const http2_connection& connection RUVIA_LIFETIMEBOUND) noexcept {
        return peek(connection).dirty_streams_;
    }
    [[nodiscard]] static std::span<const http_stream_id> dirty_streams(const http3_connection& connection RUVIA_LIFETIMEBOUND) noexcept {
        return peek(connection).dirty_streams_;
    }
    [[nodiscard]] static bool wake_all(const http2_connection& connection) noexcept {
        return peek(connection).wake_all_;
    }
    [[nodiscard]] static bool wake_all(const http3_connection& connection) noexcept {
        return peek(connection).wake_all_;
    }
    static void clear(http2_connection& connection) noexcept;
    static void clear(http3_connection& connection) noexcept;
};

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
        return slice(method_);
    }
    std::string_view method() const&& = delete;
    [[nodiscard]] std::string_view scheme() const& noexcept RUVIA_LIFETIMEBOUND {
        return slice(scheme_);
    }
    std::string_view scheme() const&& = delete;
    [[nodiscard]] std::string_view authority() const& noexcept RUVIA_LIFETIMEBOUND {
        return has_authority_ ? slice(authority_) : (has_host_ ? slice(host_) : std::string_view{});
    }
    std::string_view authority() const&& = delete;
    [[nodiscard]] std::string_view path() const& noexcept RUVIA_LIFETIMEBOUND {
        return slice(path_);
    }
    std::string_view path() const&& = delete;
    [[nodiscard]] std::string_view protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return slice(protocol_);
    }
    std::string_view protocol() const&& = delete;
    // Extended CONNECT canonical :protocol token (empty when not extended CONNECT).
    [[nodiscard]] std::string_view connect_protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return http_canonical_extended_connect_protocol(slice(protocol_));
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

    struct text_slice final {
        std::uint32_t offset_{0};
        std::uint32_t size_{0};
    };

    http_stream_request_head_event() noexcept = default;
    [[nodiscard]] const char* bytes() const noexcept {
        return overflow_ ? overflow_.get() : local_.data();
    }
    [[nodiscard]] char* bytes() noexcept {
        return overflow_ ? overflow_.get() : local_.data();
    }
    [[nodiscard]] std::string_view slice(text_slice value) const noexcept {
        return {bytes() + value.offset_, value.size_};
    }
    void grow(std::size_t capacity);
    void reserve_append(std::size_t additional);
    [[nodiscard]] text_slice append_text(std::string_view text);
    void append_header(std::string_view name, std::string_view value, detail::http_field_kind kind);
    [[nodiscard]] std::size_t regular_fields_offset() const noexcept;
    template <typename visitor_type>
    void visit_headers(const visitor_type& visit) const;

    // Text grows from the front and the field directory from the back.
    // Offsets from either end survive growth and moving the event. The
    // joined Cookie is the only gap between regular fields.
    std::array<char, 32> local_;
    std::unique_ptr<char[]> overflow_;
    std::size_t capacity_{local_.size()};
    std::uint32_t text_size_{0};
    std::uint16_t directory_size_{0};
    std::uint16_t header_count_{0};
    http_stream_id stream_id_{0};
    text_slice method_{};
    text_slice scheme_{};
    text_slice authority_{};
    text_slice host_{};
    text_slice path_{};
    text_slice protocol_{};
    text_slice cookie_{};
    std::array<http2_request_pseudo_header, 5> pseudo_header_order_{};
    std::uint8_t pseudo_header_count_{0};
    http_protocol_version protocol_version_{http_protocol_version::http2};
    http_stream_request_snapshot snapshot_{};
    http_request_expectations expectations_{};
    bool has_authority_{false};
    bool has_host_{false};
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

inline const http_field_section_budget& detail::http_stream_event_access::trailer_budget(const http_stream_message_end_event& event) noexcept {
    return event.trailer_budget_;
}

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

    [[nodiscard]] constexpr http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    [[nodiscard]] constexpr std::uint64_t error_code() const noexcept {
        return error_code_;
    }
    [[nodiscard]] constexpr std::optional<http2_error_code> try_http2_error() const noexcept {
        if (error_code_ > static_cast<std::uint64_t>(http2_error_code::http11_required)) {
            return std::nullopt;
        }
        return static_cast<http2_error_code>(error_code_);
    }
    [[nodiscard]] constexpr std::optional<http3_error_code> try_http3_error() const noexcept {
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
    [[nodiscard]] constexpr http_stream_close_source source() const noexcept {
        return source_;
    }

private:
    friend struct detail::http_stream_event_access;
    constexpr http_stream_closed_event(http_stream_id stream_id, std::uint64_t error_code, http_stream_close_source source) noexcept :
        stream_id_(stream_id),
        error_code_(error_code),
        source_(source) {}
    http_stream_id stream_id_;
    std::uint64_t error_code_;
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

}  // namespace ruvia
