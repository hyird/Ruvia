#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <nghttp2/nghttp2.h>

#include "http2_engine_support.h"
#include "http2_stream_state.h"
#include "http_binary_message.h"
#include "http_c_library_memory.h"
#include "http_multiplexed_stream_access.h"
#include "http_received_data_target.h"
#include "http_response_framing.h"
#include "http_stream_event_queue.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/websocket_handshake_common.h"

namespace ruvia::detail {

class http2_engine final {
public:
    http2_engine(http_connection_role role, const http2_engine_options& options);
    ~http2_engine();
    http2_engine(const http2_engine&) = delete;
    http2_engine& operator=(const http2_engine&) = delete;

    [[nodiscard]] http_connection_role role() const noexcept {
        return role_;
    }

    // --- inbound ---------------------------------------------------------------
    // Feed raw bytes read from the peer. nghttp2 consumes the whole span and
    // buffers any incomplete frame itself. Calling while events remain returns
    // events_pending and consumes nothing; drain next_event() first.
    // protocol_failure is terminal. DATA events borrow the accepted span
    // until the next consuming feed().
    [[nodiscard]] http2_feed_status feed(std::string_view in);
    template <http_temporary_owning_char_string input_type>
    http2_feed_status feed(input_type&&) = delete;
    [[nodiscard]] std::optional<http2_event> next_event() &;

    [[nodiscard]] bool websocket_connect_ready(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] http2_stream_receive_status stream_receive_status(std::uint32_t stream_id) const noexcept;

    // --- outbound --------------------------------------------------------------
    [[nodiscard]] http2_output_batch_result drain_output_batch(std::size_t max_bytes, std::string& into, http2_data_output_observer observer, void* observer_context);
    [[nodiscard]] bool wants_write() const noexcept {
        return output_.wants_write();
    }

    // A stale/mismatched plan is rejected distinctly before any field or stream
    // mutation. Informational status codes and HTTP/2-unrepresentable control
    // semantics are rejected as well.
    [[nodiscard]] tl::expected<http_buffered_response_write_plan, http_response_head_error> submit_response_head(std::uint32_t stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::time_t> generated_date);
    [[nodiscard]] tl::expected<http_response_stream_commit_plan, http_response_head_error> submit_streaming_response_head(std::uint32_t stream_id, http_response head, http_response_trailer_intent trailer_intent, std::optional<std::time_t> generated_date);
    [[nodiscard]] http_data_submit_result submit_data(std::uint32_t stream_id, std::string_view chunk, http_stream_end end_stream, std::size_t max_payload_bytes);
    [[nodiscard]] http_submit_status submit_interim_response_head(std::uint32_t stream_id, const http_interim_response_head& response);
    [[nodiscard]] tl::expected<websocket_extended_connect_negotiation, http_response_head_error> submit_websocket_handshake(std::uint32_t stream_id, const http_request& request, const websocket_handshake_validation_result& validation, websocket_server_handshake_options options, std::optional<std::time_t> generated_date);
    [[nodiscard]] http_submit_status submit_connect_response_head(std::uint32_t stream_id, const http_response& response, std::optional<std::time_t> generated_date);
    [[nodiscard]] tl::expected<http_stream_request_head_event, http2_push_submit_error> submit_push_promise(std::uint32_t associated_stream_id, const http_request_head_view& request);
    [[nodiscard]] http_finish_status finish_request(std::uint32_t stream_id, std::span<const http_header_view> trailers = {});
    [[nodiscard]] http_finish_status finish_response(std::uint32_t stream_id, const http_response_trailer_section& trailers);
    [[nodiscard]] http_finish_status finish_stream(std::uint32_t stream_id);
    [[nodiscard]] http_submit_status submit_origin_advertisement(std::span<const std::string_view> origins);
    [[nodiscard]] http_submit_status submit_alternative_service_advertisement(std::uint32_t stream_id, std::string_view origin, std::string_view field_value);
    [[nodiscard]] http_submit_status submit_priority_update(std::uint32_t stream_id, http_priority_fields fields);

    [[nodiscard]] http_submit_status submit_reset(std::uint32_t stream_id, http2_error_code error);
    [[nodiscard]] http_submit_status submit_ping();
    [[nodiscard]] http_submit_status submit_max_concurrent_streams(std::uint32_t limit);

    // --- lifecycle -------------------------------------------------------------
    // A connection error is terminal: its GOAWAY has been queued (unless the
    // failure was an allocation failure that left no room for it) and the I/O
    // owner must close the transport after flushing it. Graceful local/peer
    // GOAWAY is deliberately absent from this value.
    [[nodiscard]] std::optional<http2_error_code> connection_error() const noexcept {
        const auto* failure = local_connection_state_.fatal_failure();
        return failure != nullptr ? std::optional<http2_error_code>(failure->error()) : std::nullopt;
    }
    [[nodiscard]] http_submit_status begin_drain();
    [[nodiscard]] http_submit_status finish_drain();
    void terminate(http2_error_code error);
    [[nodiscard]] bool local_draining() const noexcept {
        return local_connection_state_.local_draining();
    }
    [[nodiscard]] bool peer_draining() const noexcept {
        return peer_goaway_.has_value();
    }
    [[nodiscard]] bool draining() const noexcept {
        return local_connection_state_.local_draining() || peer_goaway_.has_value();
    }
    [[nodiscard]] bool drain_final() const noexcept {
        return local_connection_state_.local_drain_final() || peer_goaway_.has_value();
    }
    [[nodiscard]] bool drained() const noexcept {
        return drain_final() && streams_.size() == 0;
    }
    [[nodiscard]] std::size_t live_native_memory_bytes() const noexcept {
        return memory_.live_bytes();
    }
    [[nodiscard]] bool header_block_in_progress() const noexcept {
        return inbound_header_block_bytes_.has_value();
    }
    // Queues the role-specific connection preface (client magic, SETTINGS and the
    // connection WINDOW_UPDATE) exactly once.
    void begin_connection();

    // --- client role -----------------------------------------------------------
    [[nodiscard]] std::size_t available_local_request_streams(std::size_t local_limit) const noexcept;
    [[nodiscard]] tl::expected<http_stream_id, http_submit_status> submit_request_head(const http_request_head_view& request, std::span<const http_header> offer = {});

    // A DATA event borrows bytes from the accepted input and retains the matching
    // receive-window debt; destroying its credit hands the bytes to
    // nghttp2_session_consume() and retires the stream once closed and debt-free.
    // Never throws.
    void return_received_data(std::uint32_t stream_id, std::uint32_t bytes) noexcept;
    [[nodiscard]] http_request_content_release_status release_request_content(std::uint32_t stream_id) noexcept;
    [[nodiscard]] std::size_t pending_data_output_bytes(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] std::optional<http2_send_window_state> send_window_state(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] bool stream_aborted(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] const std::optional<http2_peer_settings>& peer_settings() const& noexcept {
        return peer_settings_;
    }
    [[nodiscard]] std::uint64_t received_stream_progress() const noexcept {
        return received_stream_progress_;
    }
    [[nodiscard]] const http_multiplex_progress_tracker& progress() const& noexcept {
        return progress_;
    }
    const http_multiplex_progress_tracker& progress() const&& = delete;
    void clear_progress() noexcept {
        progress_.clear();
    }

    // Sends whatever nghttp2 queued outside a flushing operation (WINDOW_UPDATE
    // after a returned credit). Failures have already failed the connection and
    // are observed by the next operation.
    void flush_output() noexcept;

private:
    friend struct http2_session_callbacks;

    struct session_deleter final {
        void operator()(nghttp2_session* session) const noexcept {
            nghttp2_session_del(session);
        }
    };

    // A PUSH_PROMISE has no bound stream until the entire block is accepted.
    struct header_block_type final {
        header_block_type(http2_stream_state* stream, std::size_t max_header_list_size) noexcept :
            stream_(stream),
            decoded_size_(max_header_list_size) {}

        http2_stream_state* stream_;
        binary_field_section_size decoded_size_;
        binary_header_decoder decoder_;
        std::uint32_t associated_stream_id_{0};
        std::uint32_t promised_stream_id_{0};
        bool reject_connected_tunnel_{false};
    };

    // The DATA source every send_data() hands nghttp2. It borrows the caller's
    // bytes only while that call drains the session: each DATA frame's payload
    // is copied straight into output_, and `bytes_` advances only past payload
    // a frame actually appended. On every exit the borrow ends; a failed drain
    // is fatal, so later callbacks abort instead of reading released storage.
    // One source suffices: callbacks never re-enter send_data(), and failure
    // closes all outbound work.
    struct outbound_data_type final {
        std::string_view bytes_;
        bool borrowed_{false};
        bool finished_{false};
    };

    // --- nghttp2 plumbing (callbacks run inside mem_recv2/mem_send2) -----------
    void create_session();
    void flush_session();
    void fail_on_nghttp2_error(int error);
    void check_nghttp2(int result);
    void fail_connection(http2_error_code error);
    void discard_inbound_header_block() noexcept;

    int on_begin_frame(const nghttp2_frame_hd& header);
    void charge_non_progress_frame();
    int receive_input(std::string_view input);
    [[nodiscard]] bool account_inbound_header_fragment(const http2_frame_header& header) noexcept;
    int on_begin_headers(const nghttp2_frame& frame);
    int on_header(const nghttp2_frame& frame, std::string_view name, std::string_view value);
    int on_frame_recv(const nghttp2_frame& frame);
    int on_data_chunk_recv(std::uint8_t flags, std::uint32_t stream_id, std::string_view data);
    int on_stream_close(std::uint32_t stream_id, std::uint32_t error_code);
    int before_frame_send(const nghttp2_frame& frame);
    int on_frame_send(const nghttp2_frame& frame);
    int append_data_frame(const nghttp2_frame& frame, std::string_view header, std::size_t payload_bytes, const nghttp2_data_source& source);
    int on_extension_chunk(const nghttp2_frame_hd& header, std::string_view data);

    int begin_request_headers(const nghttp2_frame& frame);
    int begin_response_headers(const nghttp2_frame& frame);
    int begin_push_promise(const nghttp2_frame& frame);
    void finish_header_block();
    [[nodiscard]] bool finish_response_head(http2_stream_state& stream, binary_response_head_decoder& decoder);
    [[nodiscard]] bool finish_trailers(http2_stream_state& stream, binary_trailer_decoder& decoder);
    void finish_push_promise(header_block_type& block);
    void cancel_push_promise_on(std::uint32_t associated_stream_id);
    void finish_data_frame(http2_stream_state& stream);
    void on_rst_stream_frame(const nghttp2_frame& frame);
    void on_goaway_frame(const nghttp2_frame& frame);
    void on_settings_frame(const nghttp2_frame& frame);
    void on_ping_frame(const nghttp2_frame& frame);
    void on_priority_update_frame(const nghttp2_frame& frame);
    void on_advertisement_frame(const nghttp2_frame_hd& header);
    void reject_header_block(std::uint32_t stream_id, bool malformed_request_head);

    void discard_idle_priorities_before(std::uint32_t stream_id) noexcept {
        while (!idle_priorities_.empty() && idle_priorities_.back().stream_id_ < stream_id) {
            idle_priorities_.pop_back();
        }
    }

    void emit_request_headers(http2_stream_state& stream, http_stream_request_head_event head_event);
    void emit_final_response_head(http2_stream_state& stream, http_client_response_head head);

    // --- stream lifecycle ------------------------------------------------------
    [[nodiscard]] http2_stream_state* find_outbound_stream(std::uint32_t stream_id) noexcept;
    [[nodiscard]] std::optional<http_submit_status> local_request_admission_error() const noexcept;
    void retire_stream_if_complete(http2_stream_state& stream) noexcept;
    void consume_received(std::uint32_t stream_id, std::size_t bytes);

    void submit_header_frames(http2_stream_state& stream, std::span<const nghttp2_nv> fields, http_stream_end end_stream);
    [[nodiscard]] std::optional<http_response_head_error> response_head_admission_error(const http2_stream_state* stream, http_status_code status) const noexcept;
    [[nodiscard]] bool commit_final_response_head(http2_stream_state& stream, const http_response& response, const http_binary_response_head_plan& plan, std::optional<std::time_t> generated_date);
    void commit_connect_response_head(http2_stream_state& stream, std::span<const nghttp2_nv> fields, const http_response_headers* headers);
    void apply_response_priority(http2_stream_state& stream, const http_response_headers& headers);
    void send_data(std::uint32_t stream_id, std::string_view bytes, http_stream_end end_stream);
    template <typename trailers_type>
    [[nodiscard]] http_finish_status end_local_stream(http2_stream_state& stream, const trailers_type& trailers);
    [[nodiscard]] http_submit_status submit_extension_frame(http2_frame_type type, std::uint32_t stream_id, http2_extension_payload& payload);
    static nghttp2_ssize read_outbound_data(nghttp2_session* session, std::int32_t stream_id, std::uint8_t* buffer, std::size_t length, std::uint32_t* data_flags, nghttp2_data_source* source, void* user_data) noexcept;
    [[nodiscard]] http2_send_window_state native_send_window(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] std::uint32_t peer_setting(nghttp2_settings_id id) const noexcept;

    static void return_credit(void* context, http_stream_id stream_id, std::size_t bytes) noexcept;

    // Owner/local resets do not count against peer-induced budgets.
    void submit_owner_reset(http2_stream_state* stream, std::uint32_t stream_id, http2_error_code error);
    // A stream error found in Ruvia's semantics: RST_STREAM and a local close event.
    void reset_stream_for_peer_error(std::uint32_t stream_id, http2_error_code error);

    enum class close_notification_type : std::uint8_t { emit_event,
        owner_already_knows };
    bool close_stream(http2_stream_state* stream, http_stream_close_source source, http2_error_code error, close_notification_type notification = close_notification_type::emit_event);
    void finish_drain_round_trip();
    void begin_final_drain(bool locally_initiated);
    void submit_goaway(std::uint32_t last_stream_id);

    http_c_library_memory memory_;
    nghttp2_mem memory_table_;
    std::unique_ptr<nghttp2_session, session_deleter> session_;
    http2_output_buffer output_;
    outbound_data_type outbound_data_;
    http2_stream_table streams_;
    // Descending ID: opening a request consumes the smallest pending IDs
    // from the back, including skipped streams (RFC 9113 §5.1.1).
    struct idle_priority_entry final {
        std::uint32_t stream_id_;
        http_priority_fields fields_;
    };
    std::vector<idle_priority_entry> idle_priorities_;
    http_stream_event_queue<http2_event, http2_data_record, http2_goaway_event, http_priority_update, http2_received_window_update, http2_received_priority> events_;
    std::uint32_t owner_reset_promised_stream_id_{0};
    std::string extension_payload_;
    std::optional<header_block_type> header_block_;
    c_callback_failure_slot callback_failure_;

    http2_local_connection_state local_connection_state_;
    http2_local_settings local_settings_{};
    http_connection_role role_{http_connection_role::server};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    bool enable_push_{false};
    bool receive_origin_advertisements_{false};
    bool receive_frame_metadata_{false};
    // The wire cursor is independent of callbacks: nghttp2 can consume frame
    // payloads (including HPACK fragments) without exposing those frames.
    std::size_t inbound_preface_remaining_{0};
    std::array<char, http2_frame_header_bytes> inbound_frame_header_{};
    std::size_t inbound_frame_header_size_{0};
    std::size_t inbound_payload_remaining_{0};
    std::optional<std::uint64_t> inbound_header_block_bytes_;
    std::uint32_t inbound_header_block_stream_id_{0};
    bool end_header_block_on_payload_end_{false};
    http2_wire_observer wire_observer_;
    bool started_{false};
    // The peer's SETTINGS in force, captured when each SETTINGS frame is
    // applied; empty until the first one.
    std::optional<http2_peer_settings> peer_settings_{};
    bool liveness_ping_outstanding_{false};
    std::uint32_t last_peer_stream_id_{0};
    std::uint32_t highest_peer_stream_id_{0};
    std::uint32_t active_local_request_streams_{0};
    std::optional<http2_goaway_event> peer_goaway_;

    http2_abuse_budgets abuse_budgets_;
    std::uint64_t received_stream_progress_{0};
    http_multiplex_progress_tracker progress_;
    http_received_data_target::owner credit_target_;
};

// Opaque payloads of locally originated PINGs (RFC 9113 §6.7 echoes them
// unchanged); shared between drain/liveness submission and ACK dispatch.
inline constexpr std::string_view http2_drain_ping_payload = "ruviadrn";
inline constexpr std::string_view http2_liveness_ping_payload = "ruvialiv";
static_assert(http2_drain_ping_payload.size() == 8 && http2_liveness_ping_payload.size() == 8);

}  // namespace ruvia::detail
