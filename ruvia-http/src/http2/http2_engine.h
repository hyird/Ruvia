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

#include "http2/http2_engine_support.h"
#include "http2/http2_stream_state.h"
#include "message/http_response_framing.h"
#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_c_library_memory.h"
#include "multiplexed/http_received_data_target.h"
#include "multiplexed/http_stream_event_queue.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#include "ruvia/http_client_response_head.h"
#include "ruvia/http_header.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"

namespace ruvia::detail {

class http2_engine final {
public:
    struct session_deleter final {
        void operator()(nghttp2_session* session) const noexcept {
            nghttp2_session_del(session);
        }
    };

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

    struct outbound_data_type final {
        std::string_view bytes_;
        bool borrowed_{false};
        bool finished_{false};
    };

    struct idle_priority_entry final {
        std::uint32_t stream_id_;
        http_priority_fields fields_;
    };

    enum class close_notification_type : std::uint8_t {
        emit_event,
        owner_already_knows,
    };

    http2_engine(http_connection_role role, const http2_engine_options& options);
    ~http2_engine();
    http2_engine(const http2_engine&) = delete;
    http2_engine& operator=(const http2_engine&) = delete;

    // --- session & nghttp2 callbacks (http2_connection.cpp) --------------------
    void create_session();
    void begin_connection();
    void flush_session();
    void flush_output() noexcept;
    void fail_on_nghttp2_error(int error);
    void check_nghttp2(int result);
    void fail_connection(http2_error_code error);
    void discard_inbound_header_block() noexcept;
    int receive_input(std::string_view input);
    [[nodiscard]] bool account_inbound_header_fragment(const http2_frame_header& header) noexcept;
    int append_data_frame(const nghttp2_frame& frame, std::string_view header, std::size_t payload_bytes, const nghttp2_data_source& source);
    static nghttp2_ssize read_outbound_data(nghttp2_session* session, std::int32_t stream_id, std::uint8_t* buffer, std::size_t length, std::uint32_t* data_flags, nghttp2_data_source* source, void* user_data) noexcept;

    // --- frame dispatch & inbound messages (http2_frame_dispatch.cpp / http2_inbound_message.cpp) ---
    int on_begin_frame(const nghttp2_frame_hd& header);
    void charge_non_progress_frame();
    int on_begin_headers(const nghttp2_frame& frame);
    int on_header(const nghttp2_frame& frame, std::string_view name, std::string_view value);
    int on_frame_recv(const nghttp2_frame& frame);
    int on_data_chunk_recv(std::uint8_t flags, std::uint32_t stream_id, std::string_view data);
    int on_stream_close(std::uint32_t stream_id, std::uint32_t error_code);
    int before_frame_send(const nghttp2_frame& frame);
    int on_frame_send(const nghttp2_frame& frame);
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

    // --- control, flow, and stream lifecycle (http2_control_and_flow.cpp) ------
    [[nodiscard]] http2_stream_state* find_outbound_stream(std::uint32_t stream_id) noexcept;
    [[nodiscard]] std::optional<http_submit_status> local_request_admission_error() const noexcept;
    void retire_stream_if_complete(http2_stream_state& stream) noexcept;
    void consume_received(std::uint32_t stream_id, std::size_t bytes);
    void return_received_data(std::uint32_t stream_id, std::uint32_t bytes) noexcept;
    static void return_credit(void* context, http_stream_id stream_id, std::size_t bytes) noexcept;
    [[nodiscard]] http2_send_window_state native_send_window(std::uint32_t stream_id) const noexcept;
    [[nodiscard]] std::uint32_t local_setting(nghttp2_settings_id id) const noexcept;
    [[nodiscard]] std::uint32_t peer_setting(nghttp2_settings_id id) const noexcept;
    void submit_owner_reset(http2_stream_state* stream, std::uint32_t stream_id, http2_error_code error);
    void reset_stream_for_peer_error(std::uint32_t stream_id, http2_error_code error);
    bool close_stream(http2_stream_state* stream, http_stream_close_source source, http2_error_code error, close_notification_type notification = close_notification_type::emit_event);
    void finish_drain_round_trip();
    void begin_final_drain(bool locally_initiated);
    void submit_goaway(std::uint32_t last_stream_id);

    // --- outbound submission helpers (http2_submit.cpp) ------------------------
    void submit_header_frames(http2_stream_state& stream, std::span<const nghttp2_nv> fields, http_stream_end end_stream);
    [[nodiscard]] std::optional<http_response_head_error> response_head_admission_error(const http2_stream_state* stream, http_status_code status) const noexcept;
    [[nodiscard]] bool commit_final_response_head(http2_stream_state& stream, const http_response& response, const http_binary_response_head_plan& plan, std::optional<std::time_t> generated_date);
    void commit_connect_response_head(http2_stream_state& stream, std::span<const nghttp2_nv> fields, const http_response_headers* headers);
    void apply_response_priority(http2_stream_state& stream, const http_response_headers& headers);
    void send_data(std::uint32_t stream_id, std::string_view bytes, http_stream_end end_stream);
    template <typename trailers_type>
    [[nodiscard]] http_finish_status end_local_stream(http2_stream_state& stream, const trailers_type& trailers);
    [[nodiscard]] http_submit_status submit_extension_frame(http2_frame_type type, std::uint32_t stream_id, http2_extension_payload& payload);
    [[nodiscard]] tl::expected<http_stream_id, http_submit_status> submit_request_head(const http_request_head_view& request, std::span<const http_header> offer = {});

    http_c_library_memory memory_;
    nghttp2_mem memory_table_;
    std::unique_ptr<nghttp2_session, session_deleter> session_;
    http2_output_buffer output_;
    outbound_data_type outbound_data_;
    http2_stream_table streams_;
    std::vector<idle_priority_entry> idle_priorities_;
    http_stream_event_queue<http2_event, http2_data_record, http2_goaway_event, http_priority_update, http2_received_window_update, http2_received_priority> events_;
    std::uint32_t owner_reset_promised_stream_id_{0};
    std::string extension_payload_;
    std::optional<header_block_type> header_block_;
    c_callback_failure_slot callback_failure_;

    http2_local_connection_state local_connection_state_;
    http2_local_settings local_settings_{};
    std::uint32_t pending_local_max_concurrent_streams_{128};
    http_connection_role role_{http_connection_role::server};
    http_request_target_policy request_target_policy_{http_request_target_policy::strict_rfc3986};
    bool enable_push_{false};
    bool receive_origin_advertisements_{false};
    bool receive_frame_metadata_{false};
    std::size_t inbound_preface_remaining_{0};
    std::array<char, http2_frame_header_bytes> inbound_frame_header_{};
    std::size_t inbound_frame_header_size_{0};
    std::size_t inbound_payload_remaining_{0};
    std::optional<std::uint64_t> inbound_header_block_bytes_;
    std::uint32_t inbound_header_block_stream_id_{0};
    bool end_header_block_on_payload_end_{false};
    http2_wire_observer wire_observer_;
    bool started_{false};
    std::optional<http2_peer_settings> peer_settings_{};
    bool liveness_ping_outstanding_{false};
    std::uint32_t last_peer_stream_id_{0};
    std::uint32_t highest_peer_stream_id_{0};
    std::uint32_t active_local_request_streams_{0};
    std::uint32_t active_peer_request_streams_{0};
    std::optional<http2_goaway_event> peer_goaway_;

    http2_abuse_budgets abuse_budgets_;
    std::uint64_t received_stream_progress_{0};
    http_multiplex_progress_tracker progress_;
    http_multiplex_progress_access::retired_reset_observer retired_reset_observer_{};
    void* retired_reset_context_{};
    http_received_data_target::owner credit_target_;
};

// Opaque payloads of locally originated PINGs (RFC 9113 §6.7 echoes them
// unchanged); shared between drain/liveness submission and ACK dispatch.
inline constexpr std::string_view http2_drain_ping_payload = "ruviadrn";
inline constexpr std::string_view http2_liveness_ping_payload = "ruvialiv";
static_assert(http2_drain_ping_payload.size() == 8 && http2_liveness_ping_payload.size() == 8);

}  // namespace ruvia::detail
