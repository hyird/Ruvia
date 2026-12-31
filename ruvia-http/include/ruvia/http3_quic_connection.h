#pragma once

#ifdef RUVIA_ENABLE_HTTP3

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_connection.h"
#include "ruvia/ip_address.h"
#include "ruvia/quic_types.h"

extern "C" {
struct ngtcp2_conn;
struct ngtcp2_callbacks;
}

namespace ruvia {

class http_codec_memory;

namespace detail {
struct http3_quic_output_access;
}

// Socket addresses of one QUIC path (RFC 9000 §9) as pure value endpoints.
struct http3_quic_path final {
    ip_endpoint local_{};
    ip_endpoint remote_{};
    std::uintptr_t user_data_{0};

    [[nodiscard]] friend constexpr bool operator==(const http3_quic_path&, const http3_quic_path&) noexcept = default;
};

enum class http3_quic_status : std::uint8_t {
    accepted,
    would_block,
    // The connection entered its closing or draining period (RFC 9000 §10.2):
    // a CONNECTION_CLOSE was sent or received, or the idle timeout expired.
    // No further packet is processed; the owner keeps the connection only to
    // let late peer packets drain until close_period() elapses.
    closed,
    invalid_state,
    transport_error,
    application_error,
};

struct http3_quic_datagram_result final {
    http3_quic_status status_{http3_quic_status::accepted};
    std::size_t written_bytes_{0};
    http3_quic_path path_{};
    std::uint32_t ecn_{0};
    std::optional<std::uint64_t> transport_error_code_{};
    std::optional<http3_error_code> application_error_code_{};
};

struct http3_quic_result final {
    http3_quic_status status_{http3_quic_status::accepted};
    std::optional<std::uint64_t> transport_error_code_{};
    std::optional<http3_error_code> application_error_code_{};
};

// Installs QUIC-TLS crypto callbacks on the private `ngtcp2_callbacks` table
// (for example via `<ngtcp2/ngtcp2_crypto.h>` in the TLS/I/O layer). The
// connection overwrites every stream, ACK, flow-control and lifecycle slot
// afterwards, so `ruvia-http` exposes no `<ngtcp2/ngtcp2.h>` header dependency.
using http3_quic_configure_crypto_callbacks = void (*)(ngtcp2_callbacks& callbacks) noexcept;

// Connection lifecycle notifications for the owner; each, when set, receives
// callback_context_. Returning false fails the connection with a callback
// failure.
struct http3_quic_owner_callbacks final {
    bool (*get_new_connection_id_)(quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t cid_size, void* context) noexcept {nullptr};
    bool (*remove_connection_id_)(const quic_cid& cid, void* context) noexcept {nullptr};
    bool (*handshake_completed_)(void* context) noexcept {nullptr};
    bool (*handshake_confirmed_)(void* context) noexcept {nullptr};
    bool (*recv_stateless_reset_)(const http3_quic_stateless_reset_token& token, void* context) noexcept {nullptr};
    bool (*tls_early_data_rejected_)(void* context) noexcept {nullptr};
};

// HTTP/3 protocol settings owned by http3_quic_connection (which supplies its
// own DATA credit sink, event payload ownership, and shared native memory budget).
struct http3_quic_server_http_options final {
    std::uint64_t max_field_section_size_{64 * 1024};
    std::size_t max_concurrent_streams_{100};
    std::uint64_t qpack_max_dtable_capacity_{4096};
    std::uint64_t qpack_blocked_streams_{16};
    std::size_t max_stream_output_bytes_{256 * 1024};
    bool enable_connect_protocol_{false};
    bool enable_h3_datagram_{false};
    borrowed_span<std::string_view> origins_{};
    http3_frame_observer frame_observer_{nullptr};
    http3_field_observer field_observer_{nullptr};
    void* observer_context_{nullptr};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
};

struct http3_quic_client_http_options final {
    std::uint64_t max_field_section_size_{64 * 1024};
    std::size_t max_concurrent_streams_{100};
    std::uint64_t qpack_max_dtable_capacity_{4096};
    std::uint64_t qpack_blocked_streams_{16};
    std::size_t max_stream_output_bytes_{256 * 1024};
    bool enable_h3_datagram_{false};
    http3_frame_observer frame_observer_{nullptr};
    http3_field_observer field_observer_{nullptr};
    void* observer_context_{nullptr};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
};

struct http3_quic_server_options final {
    http3_quic_configure_crypto_callbacks configure_crypto_callbacks_{nullptr};
    http3_quic_owner_callbacks owner_callbacks_{};
    quic_cid source_connection_id_{};
    quic_cid destination_connection_id_{};
    // Required (RFC 9000 §7.3): the Destination Connection ID of the client's
    // first Initial packet (extracted from the Retry token when Retry was used).
    quic_cid original_destination_connection_id_{};
    // The Source Connection ID sent in the Retry packet that the client echoed
    // as the Destination Connection ID of its second Initial (RFC 9000 §7.3,
    // §18.2). Requires retry_token_ to be non-empty.
    std::optional<quic_cid> retry_source_connection_id_{};
    // Validated Retry token from the client's second Initial (RFC 9000 §8.1.2).
    // Lifts the anti-amplification limit in ngtcp2.
    borrowed_bytes retry_token_{};
    // Stateless reset token of source_connection_id_ (RFC 9000 §10.3), sent as
    // a transport parameter.
    std::optional<http3_quic_stateless_reset_token> stateless_reset_token_{};
    // Forbids client connection migration (RFC 9000 §9).
    bool disable_active_migration_{false};
    http3_quic_path initial_path_{};
    std::uint32_t version_{quic_version_v1};
    quic_timestamp initial_timestamp_{0};
    // Positive duration or std::nullopt to disable; zero or negative throws std::invalid_argument.
    std::optional<std::chrono::nanoseconds> handshake_timeout_{std::chrono::seconds{30}};
    std::optional<std::chrono::nanoseconds> idle_timeout_{std::chrono::seconds{30}};
    std::uint64_t initial_max_data_{16 * 1024 * 1024};
    std::uint64_t initial_max_stream_data_{1024 * 1024};
    std::uint64_t initial_max_streams_bidi_{100};
    std::uint64_t initial_max_streams_uni_{16};
    std::uint64_t active_connection_id_limit_{4};
    std::size_t max_udp_payload_size_{1350};
    std::size_t max_pending_datagram_bytes_{64 * 1024};
    void* callback_context_{nullptr};
    http3_quic_server_http_options http3_{};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
};

struct http3_quic_client_options final {
    http3_quic_configure_crypto_callbacks configure_crypto_callbacks_{nullptr};
    http3_quic_owner_callbacks owner_callbacks_{};
    quic_cid source_connection_id_{};
    quic_cid destination_connection_id_{};
    http3_quic_path initial_path_{};
    std::uint32_t version_{quic_version_v1};
    quic_timestamp initial_timestamp_{0};
    // Positive duration or std::nullopt to disable; zero or negative throws std::invalid_argument.
    std::optional<std::chrono::nanoseconds> handshake_timeout_{std::chrono::seconds{30}};
    std::optional<std::chrono::nanoseconds> idle_timeout_{std::chrono::seconds{30}};
    std::uint64_t initial_max_data_{16 * 1024 * 1024};
    std::uint64_t initial_max_stream_data_{1024 * 1024};
    std::uint64_t initial_max_streams_bidi_{100};
    std::uint64_t initial_max_streams_uni_{16};
    std::uint64_t active_connection_id_limit_{4};
    std::size_t max_udp_payload_size_{1350};
    std::size_t max_pending_datagram_bytes_{64 * 1024};
    void* callback_context_{nullptr};
    http3_quic_client_http_options http3_{};
    http_codec_memory* memory_{nullptr};
    std::size_t max_native_memory_bytes_{(std::numeric_limits<std::size_t>::max)()};
};

// One QUIC v1 + HTTP/3 connection. ngtcp2 owns packet, loss recovery and flow
// control; nghttp3 owns QPACK and HTTP stream framing. The caller owns UDP and
// TLS. Received DATA and HTTP Datagrams own their payloads even after the
// next input packet; drain pending events before supplying that packet.
class http3_quic_connection final {
public:
    [[nodiscard]] static http3_quic_connection client(const http3_quic_client_options& options);
    [[nodiscard]] static http3_quic_connection server(const http3_quic_server_options& options);

    ~http3_quic_connection();
    http3_quic_connection(const http3_quic_connection&) = delete;
    http3_quic_connection& operator=(const http3_quic_connection&) = delete;
    http3_quic_connection(http3_quic_connection&&) noexcept;
    http3_quic_connection& operator=(http3_quic_connection&&) noexcept;

    [[nodiscard]] http_connection_role role() const noexcept;
    // For the QUIC-TLS adapter's connection reference (ngtcp2_crypto_conn_ref::get_conn).
    [[nodiscard]] ngtcp2_conn* native() & noexcept RUVIA_LIFETIMEBOUND;
    ngtcp2_conn* native() && = delete;
    [[nodiscard]] const ngtcp2_conn* native() const& noexcept RUVIA_LIFETIMEBOUND;
    const ngtcp2_conn* native() const&& = delete;
    [[nodiscard]] void* callback_context() const noexcept;
    void set_tls_session(void* tls_session) noexcept;
    [[nodiscard]] bool handshake_completed() const noexcept;
    [[nodiscard]] bool after_retry() const noexcept;
    [[nodiscard]] bool stateless_reset_received() const noexcept;

    [[nodiscard]] http3_quic_status start_http3();
    [[nodiscard]] bool http3_started() const noexcept;
    // Returns no stream while HTTP/3 is draining, even with available QUIC credit.
    [[nodiscard]] std::optional<http_stream_id> open_request_stream();

    [[nodiscard]] http3_quic_status start_early_http3(byte_view transport_parameters, http3_peer_settings settings);
    [[nodiscard]] http3_quic_status reject_early_data();
    [[nodiscard]] bool early_data_rejected() const noexcept;
    [[nodiscard]] std::optional<std::size_t> encode_early_transport_parameters(mutable_byte_view output) const noexcept;

    [[nodiscard]] http3_quic_path current_path() const noexcept;
    [[nodiscard]] http3_quic_result migrate(const http3_quic_path& path, quic_timestamp timestamp);

    [[nodiscard]] http3_quic_status submit_datagram(http_stream_id stream_id, byte_view payload);
    [[nodiscard]] std::size_t max_datagram_payload_size(http_stream_id stream_id) const noexcept;
    [[nodiscard]] http3_quic_result receive_datagram(const http3_quic_path& path, std::uint32_t ecn, byte_view bytes, quic_timestamp timestamp);
    [[nodiscard]] http3_quic_datagram_result next_datagram(std::span<std::byte> buffer, quic_timestamp timestamp);
    [[nodiscard]] http3_quic_result expire_timers(quic_timestamp timestamp);
    [[nodiscard]] quic_timestamp expiry() const noexcept;

    void reset_stream(http_stream_id stream_id, http3_error_code error) noexcept;
    void reset_send_stream(http_stream_id stream_id, http3_error_code error) noexcept;
    void stop_receiving(http_stream_id stream_id, http3_error_code error) noexcept;
    void close(http3_error_code error) noexcept;
    [[nodiscard]] bool closed() const noexcept;
    [[nodiscard]] std::chrono::nanoseconds close_period() const noexcept;

    [[nodiscard]] std::optional<http3_event> next_event() &;
    std::optional<http3_event> next_event() && = delete;
    [[nodiscard]] const http3_connection& http3() const& noexcept RUVIA_LIFETIMEBOUND;
    const http3_connection& http3() const&& = delete;

    // Safe application-layer HTTP/3 stream operations routed through the QUIC
    // owner so transport-coupled hooks (next_event, read_stream, output pacing)
    // cannot be bypassed.
    [[nodiscard]] http_submit_status submit_request_head(http_stream_id stream_id, const http_request_head_view& request);
    [[nodiscard]] http_submit_status submit_websocket_request_head(http_stream_id stream_id, const websocket_client_negotiation& negotiation, std::string_view scheme, std::string_view authority, std::string_view target, borrowed_http_headers headers = {}, http_request_field_source source = http_request_field_source::generated);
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
    [[nodiscard]] http_finish_status finish_stream(http_stream_id stream_id);
    [[nodiscard]] http_finish_status finish_request(http_stream_id stream_id, argument_list<http_header_view> trailers = {});
    [[nodiscard]] tl::expected<http_buffered_response_write_plan, http_response_head_error> submit_response_head(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] tl::expected<http_response_stream_commit_plan, http_response_head_error> submit_streaming_response_head(http_stream_id stream_id, http_response response, http_response_trailer_intent trailer_intent = http_response_trailer_intent::none, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] http_submit_status submit_interim_response_head(http_stream_id stream_id, const http_interim_response_head& response);
    [[nodiscard]] http_finish_status finish_response(http_stream_id stream_id, const http_response_trailer_section& trailers);
    [[nodiscard]] http_submit_status submit_connect_response_head(http_stream_id stream_id, const http_response& response, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] tl::expected<websocket_extended_connect_negotiation, http_response_head_error> submit_websocket_handshake(http_stream_id stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options = {}, std::optional<std::time_t> generated_date = std::nullopt);
    [[nodiscard]] http_submit_status submit_origin_advertisement(argument_list<std::string_view> origins);
    [[nodiscard]] http_submit_status submit_priority_update(http_stream_id stream_id, http_priority_fields fields);
    [[nodiscard]] http_submit_status begin_drain();
    [[nodiscard]] http_submit_status finish_drain();
    [[nodiscard]] bool has_pending_http3_output();

    [[nodiscard]] std::optional<http3_error_code> application_error() const noexcept;
    [[nodiscard]] std::optional<std::uint64_t> transport_error() const noexcept;
    [[nodiscard]] std::size_t live_native_memory_bytes() const noexcept;

private:
    friend struct detail::http3_quic_output_access;
    friend struct detail::http_multiplex_progress_access;
    [[nodiscard]] http_data_submit_result submit_data_owned(http_stream_id stream_id, outbound_bytes&& bytes, http_stream_end end_stream);
    struct engine_options;
    class impl;
    explicit http3_quic_connection(http_connection_role role, const engine_options& options);
    std::unique_ptr<impl> impl_;
};

enum class quic_packet_version_status : std::uint8_t {
    ok,
    version_negotiation,
    invalid,
};

struct quic_packet_version_cid final {
    quic_packet_version_status status_{quic_packet_version_status::invalid};
    std::uint32_t version_{0};
    byte_view dcid_{};
    byte_view scid_{};
};

struct quic_initial_packet_header final {
    std::uint32_t version_{0};
    quic_cid dcid_{};
    quic_cid scid_{};
    byte_view token_{};
};

// Decodes the version and connection IDs of an incoming UDP datagram for
// demultiplexing and Version Negotiation (RFC 9000 §17.2, §17.3). `dcid_` and
// `scid_` borrow `packet`.
[[nodiscard]] quic_packet_version_cid decode_quic_packet_version_cid(byte_view packet RUVIA_LIFETIMEBOUND, std::size_t short_dcid_size) noexcept;
template <typename packet_type>
    requires detail::temporary_owning_contiguous_range<packet_type, std::byte>
quic_packet_version_cid decode_quic_packet_version_cid(packet_type&&, std::size_t) = delete;
quic_packet_version_cid decode_quic_packet_version_cid(std::initializer_list<std::byte>, std::size_t) = delete;

// Validates and decodes a client Initial packet suitable for accepting a new
// server connection (RFC 9000 §7.2, §14.1). `token_` borrows `packet`.
[[nodiscard]] std::optional<quic_initial_packet_header> decode_quic_initial_packet(byte_view packet RUVIA_LIFETIMEBOUND) noexcept;
template <typename packet_type>
    requires detail::temporary_owning_contiguous_range<packet_type, std::byte>
std::optional<quic_initial_packet_header> decode_quic_initial_packet(packet_type&&) = delete;
std::optional<quic_initial_packet_header> decode_quic_initial_packet(std::initializer_list<std::byte>) = delete;

// Writes a QUIC Version Negotiation packet (RFC 9000 §17.2.1). Returns the
// number of bytes written, or 0 for insufficient space, a CID longer than
// 255 bytes, or an empty supported-version list.
[[nodiscard]] std::size_t write_quic_version_negotiation_packet(mutable_byte_view output, std::uint8_t unused_random, byte_view dcid, byte_view scid, argument_list<std::uint32_t> supported_versions) noexcept;

// Writes a QUIC Stateless Reset packet (RFC 9000 §10.3) into `output`, using
// at most `max_packet_bytes` (pass `trigger_datagram_bytes - 1` so the packet
// is strictly smaller than the datagram that triggered it, RFC 9000 §10.3.3).
[[nodiscard]] std::size_t write_http3_quic_stateless_reset(const http3_quic_stateless_reset_token& token, byte_view random_bytes, mutable_byte_view output, std::size_t max_packet_bytes) noexcept;

}  // namespace ruvia

#endif  // RUVIA_ENABLE_HTTP3
