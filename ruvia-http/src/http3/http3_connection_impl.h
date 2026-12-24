#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include <nghttp3/nghttp3.h>

#include "http3/http3_control_extension.h"
#include "http3/http3_options.h"
#include "http3/http3_output_queue.h"
#include "http3/http3_raw_header_inspector.h"
#include "http_multiplexed_stream_access.h"
#include "indexed_stream_table.h"
#include "message/http_response_framing.h"
#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_c_library_memory.h"
#include "multiplexed/http_received_data_target.h"
#include "multiplexed/http_stream_event_queue.h"
#include "ruvia/byte_view.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http_connection_advertisement.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response.h"
#include "ruvia/http_status.h"
#include "ruvia/outbound_bytes.h"

namespace ruvia::detail {

// Restores a flag or optional state slot on scope exit, even when a callback
// throws or nghttp3 reports an error.
template <typename value_type>
class scoped_value_guard final {
public:
    scoped_value_guard(value_type& slot, value_type temporary_value) noexcept :
        slot_(slot),
        previous_(std::exchange(slot, std::move(temporary_value))) {}
    scoped_value_guard(const scoped_value_guard&) = delete;
    scoped_value_guard& operator=(const scoped_value_guard&) = delete;
    ~scoped_value_guard() {
        slot_ = std::move(previous_);
    }

private:
    value_type& slot_;
    value_type previous_;
};

// Monotonic HTTP/3 graceful-drain state machine (RFC 9114 §5.2).
// Local drain progresses open -> notice_sent (server shutdown notice) ->
// final_submitted (final GOAWAY queued). Peer GOAWAY is orthogonal and
// immediately makes draining()/drain_final() true without marking local_draining().
class http3_drain_state final {
public:
    struct open_phase final {};
    struct notice_sent_phase final {};
    struct final_submitted_phase final {
        bool locally_initiated_{false};
    };

    [[nodiscard]] bool local_draining() const noexcept {
        if (std::holds_alternative<notice_sent_phase>(local_)) {
            return true;
        }
        if (const auto* final_phase = std::get_if<final_submitted_phase>(&local_)) {
            return final_phase->locally_initiated_;
        }
        return false;
    }

    [[nodiscard]] bool local_drain_final() const noexcept {
        const auto* final_phase = std::get_if<final_submitted_phase>(&local_);
        return final_phase != nullptr && final_phase->locally_initiated_;
    }

    [[nodiscard]] bool final_goaway_submitted() const noexcept {
        return std::holds_alternative<final_submitted_phase>(local_);
    }

    [[nodiscard]] bool peer_draining() const noexcept {
        return peer_draining_;
    }

    [[nodiscard]] bool draining() const noexcept {
        return local_draining() || peer_draining_;
    }

    [[nodiscard]] bool drain_final() const noexcept {
        return local_drain_final() || peer_draining_;
    }

    void mark_notice_sent() noexcept {
        if (std::holds_alternative<open_phase>(local_)) {
            local_ = notice_sent_phase{};
        }
    }

    void mark_final_submitted(bool locally_initiated) noexcept {
        const bool initiated = locally_initiated || local_draining();
        local_ = final_submitted_phase{.locally_initiated_ = initiated};
    }

    void mark_peer_draining() noexcept {
        peer_draining_ = true;
    }

private:
    std::variant<open_phase, notice_sent_phase, final_submitted_phase> local_{open_phase{}};
    bool peer_draining_{false};
};

}  // namespace ruvia::detail

namespace ruvia {

class http3_connection::impl final {
public:
    enum class send_phase : std::uint8_t {
        head_pending,
        head_ended,
        body_open,
        body_stalled,
        body_ended,
        trailers_ended,
    };

    // Application submission and QUIC acceptance advance independently.
    enum class write_phase : std::uint8_t {
        open,
        blocked,
        fin_ready,
        fin_blocked,
        fin_committed,
        aborted,
    };

    enum class receive_phase : std::uint8_t {
        head_pending,
        informational_head,
        content,
        tunnel,
        rejected_connect,
        ended,
        tunnel_ended,
        aborted_before_head,
        aborted_after_informational,
        aborted_after_head,
        aborted_tunnel,
    };

    enum class stream_disposition : std::uint8_t {
        normal,
        rejected_message,
        unprocessed,
    };

    // Each connection lends one slot per section kind. A stream owns its
    // section separately only when another stream is still using that slot.
    template <typename section_type>
    class field_section final {
    public:
        explicit field_section(std::optional<section_type>& slot) :
            slot_(slot) {
            if (slot_) {
                owned_ = std::make_unique<section_type>();
            } else {
                slot_.emplace();
            }
        }
        field_section(const field_section&) = delete;
        field_section& operator=(const field_section&) = delete;
        field_section(field_section&&) = delete;
        field_section& operator=(field_section&&) = delete;
        ~field_section() {
            if (!owned_) {
                slot_.reset();
            }
        }

        [[nodiscard]] section_type& get() & noexcept RUVIA_LIFETIMEBOUND {
            return owned_ ? *owned_ : *slot_;
        }

    private:
        std::optional<section_type>& slot_;
        std::unique_ptr<section_type> owned_;
    };

    using head_section = field_section<detail::binary_header_decoder>;
    using trailer_section = field_section<detail::binary_trailer_decoder>;

    // The reader pins whole chunks, but ACKs return the stream budget by byte.
    class body_output final {
    public:
        void append(byte_view bytes, outbound_bytes* owner);
        void discard_unprovided(outbound_bytes* restore = nullptr) noexcept;
        void acknowledge(std::uint64_t bytes);

        [[nodiscard]] byte_view provide() & noexcept RUVIA_LIFETIMEBOUND;
        [[nodiscard]] bool has_unprovided() const noexcept {
            return chunks_.has_unprovided();
        }
        [[nodiscard]] std::size_t pending_bytes() const noexcept {
            return pending_bytes_;
        }

    private:
        detail::http3_output_queue<detail::http3_output_chunk> chunks_;
        std::size_t ack_offset_{0};
        std::size_t pending_bytes_{0};
    };

    struct stream_state;

    // Intrusive queue of fin_ready streams whose addresses stay stable until
    // erase_with(). Neither exposing a FIN nor returning credit may allocate.
    class fin_ready_list final {
    public:
        struct link final {
        private:
            friend class fin_ready_list;
            stream_state* previous_{nullptr};
            stream_state* next_{nullptr};
            bool linked_{false};
        };

        [[nodiscard]] stream_state* front() const noexcept {
            return first_;
        }
        void push_back(stream_state& stream) noexcept;
        void erase(stream_state& stream) noexcept;

    private:
        stream_state* first_{nullptr};
        stream_state* last_{nullptr};
    };

    struct stream_state final {
        explicit stream_state(std::int64_t id) noexcept :
            id_(id) {}

        const std::int64_t id_;
        std::uint64_t committed_unacked_{0};
        fin_ready_list::link fin_link_;
        body_output body_;
        detail::http3_frame_scanner output_scanner_;
        // One section at a time. Completed trailers retain their budget until FIN.
        std::variant<std::monostate, head_section, trailer_section> section_;
        std::size_t building_field_count_{0};
        detail::binary_field_section_size building_header_size_{0};
        detail::http_local_content_state local_content_;
        detail::http_remote_content_state remote_content_;
        std::optional<http_stream_close_source> abort_source_;
        // QPACK observation can outlive a rejected decoder, but ends before
        // the decoded trailers are handed off at FIN.
        std::optional<http3_field_section_kind> decoding_section_;
        http_known_method request_method_{http_known_method::unknown};
        send_phase send_phase_{send_phase::head_pending};
        detail::http_request_continue_gate request_continue_gate_;
        write_phase write_phase_{write_phase::open};
        receive_phase receive_phase_{receive_phase::head_pending};
        stream_disposition disposition_{stream_disposition::normal};
        // Server: the decoded WebSocket request head did not carry FIN.
        bool websocket_bootstrap_ : 1 {false};
        bool early_data_ : 1 {false};

        [[nodiscard]] bool is_connect_request() const noexcept {
            return request_method_ == http_known_method::connect;
        }
        [[nodiscard]] bool head_submitted() const noexcept {
            return send_phase_ != send_phase::head_pending;
        }
        [[nodiscard]] bool write_aborted() const noexcept {
            return write_phase_ == write_phase::aborted;
        }
        [[nodiscard]] bool body_reader_blocked() const noexcept {
            return send_phase_ == send_phase::body_stalled;
        }
        [[nodiscard]] bool body_open() const noexcept {
            return !write_aborted() && (send_phase_ == send_phase::body_open || send_phase_ == send_phase::body_stalled);
        }
        [[nodiscard]] bool read_aborted() const noexcept {
            return receive_phase_ == receive_phase::aborted_before_head || receive_phase_ == receive_phase::aborted_after_informational || receive_phase_ == receive_phase::aborted_after_head || receive_phase_ == receive_phase::aborted_tunnel;
        }
        [[nodiscard]] bool received_head() const noexcept {
            return receive_phase_ != receive_phase::head_pending && receive_phase_ != receive_phase::informational_head && receive_phase_ != receive_phase::aborted_before_head && receive_phase_ != receive_phase::aborted_after_informational;
        }
        [[nodiscard]] bool received_any_response_head() const noexcept {
            return receive_phase_ != receive_phase::head_pending && receive_phase_ != receive_phase::aborted_before_head;
        }
        [[nodiscard]] bool tunnel_active() const noexcept {
            return receive_phase_ == receive_phase::tunnel || receive_phase_ == receive_phase::tunnel_ended || receive_phase_ == receive_phase::aborted_tunnel;
        }
        // A pending client CONNECT may send FIN, but not DATA before the 2xx.
        [[nodiscard]] bool data_allowed(http_connection_role role) const noexcept {
            return role != http_connection_role::client || !is_connect_request() || tunnel_active();
        }
        [[nodiscard]] bool body_finished() const noexcept {
            return send_phase_ == send_phase::body_ended || send_phase_ == send_phase::trailers_ended;
        }
        [[nodiscard]] bool write_open_on_transport() const noexcept {
            return !write_aborted() && write_phase_ != write_phase::fin_committed;
        }
        [[nodiscard]] bool read_open_on_transport() const noexcept {
            return receive_phase_ == receive_phase::head_pending || receive_phase_ == receive_phase::informational_head || receive_phase_ == receive_phase::content || receive_phase_ == receive_phase::tunnel || receive_phase_ == receive_phase::rejected_connect;
        }
        [[nodiscard]] bool websocket_bootstrap_pending() const noexcept {
            return websocket_bootstrap_ && !head_submitted() && read_open_on_transport() && write_open_on_transport();
        }
        [[nodiscard]] bool unprocessed() const noexcept {
            return disposition_ == stream_disposition::unprocessed;
        }
        [[nodiscard]] bool rejected_message() const noexcept {
            return disposition_ == stream_disposition::rejected_message;
        }

        void receive_informational_head() noexcept {
            receive_phase_ = receive_phase::informational_head;
        }
        void receive_final_head(bool tunnel) noexcept {
            receive_phase_ = tunnel ? receive_phase::tunnel : receive_phase::content;
        }
        void reject_connect_tunnel() noexcept {
            switch (receive_phase_) {
                case receive_phase::tunnel:
                    receive_phase_ = receive_phase::rejected_connect;
                    break;
                case receive_phase::tunnel_ended:
                    receive_phase_ = receive_phase::ended;
                    break;
                case receive_phase::aborted_tunnel:
                    receive_phase_ = receive_phase::aborted_after_head;
                    break;
                default:
                    break;
            }
        }
        void finish_read() noexcept {
            receive_phase_ = receive_phase_ == receive_phase::tunnel ? receive_phase::tunnel_ended : receive_phase::ended;
        }
        void abort_read() noexcept {
            switch (receive_phase_) {
                case receive_phase::head_pending:
                    receive_phase_ = receive_phase::aborted_before_head;
                    break;
                case receive_phase::informational_head:
                    receive_phase_ = receive_phase::aborted_after_informational;
                    break;
                case receive_phase::content:
                case receive_phase::rejected_connect:
                case receive_phase::ended:
                    receive_phase_ = receive_phase::aborted_after_head;
                    break;
                case receive_phase::tunnel:
                case receive_phase::tunnel_ended:
                    receive_phase_ = receive_phase::aborted_tunnel;
                    break;
                case receive_phase::aborted_before_head:
                case receive_phase::aborted_after_informational:
                case receive_phase::aborted_after_head:
                case receive_phase::aborted_tunnel:
                    break;
            }
        }
    };

    using stream_table = detail::indexed_stream_table<std::int64_t, stream_state>;

    struct conn_deleter final {
        void operator()(nghttp3_conn* conn) const noexcept {
            nghttp3_conn_del(conn);
        }
    };

    impl(http_connection_role role, const detail::http3_engine_options& options, std::uint64_t initial_client_stream_limit, detail::http_c_library_memory* shared_memory = nullptr);
    ~impl();
    impl(const impl&) = delete;
    impl& operator=(const impl&) = delete;

    // --- lifecycle & status mapping (http3_connection.cpp) --------------------
    [[nodiscard]] http3_transport_result fail(int library_error) noexcept;
    [[nodiscard]] http3_transport_status transport_status_from(int result) noexcept;
    // The native ID for a transport stream operation, or the status it reports
    // on a failed connection or an out-of-range ID.
    [[nodiscard]] tl::expected<std::int64_t, http3_transport_status> transport_stream_id(http_stream_id stream_id) const noexcept {
        if (connection_error_) {
            return tl::unexpected(http3_transport_status::closed);
        }
        const auto native_id = detail::try_http3_stream_id(stream_id);
        if (!native_id) {
            return tl::unexpected(http3_transport_status::invalid_state);
        }
        return *native_id;
    }
    [[nodiscard]] std::uint64_t* unidirectional_unacked(std::int64_t stream_id) noexcept {
        for (auto& stream : local_unidirectional_output_) {
            if (stream.id_ == stream_id) {
                return &stream.committed_unacked_;
            }
        }
        return nullptr;
    }
    [[nodiscard]] std::size_t count_accepted_data(const http3_stream_output& output, std::size_t bytes) noexcept;
    void discard_output_offer(std::int64_t stream_id) noexcept {
        if (output_offer_ && output_offer_->id_ == stream_id) {
            output_offer_.reset();
        }
    }
    void set_write_phase(stream_state& stream, write_phase phase) noexcept;
    void abort_stream_write(stream_state& stream) noexcept {
        discard_output_offer(stream.id_);
        set_write_phase(stream, write_phase::aborted);
        // QUIC can still own buffers published before the reset request.
        // Only discard DATA that has never been handed to nghttp3.
        stream.body_.discard_unprovided();
        nghttp3_conn_shutdown_stream_write(connection_.get(), stream.id_);
    }
    void mark_stream_read_aborted(stream_state& stream) noexcept {
        abandon_header_block(stream);
        stream.abort_read();
        raw_header_inspector_.abort_stream_read(stream.id_);
    }
    void abort_stream_read(stream_state& stream);
    [[nodiscard]] http_submit_status submit_status_from(int result) noexcept;
    void throw_if_no_memory(int result);
    void rethrow_callback_error();

    template <typename function_type>
    static int callback_guard(impl& self, function_type&& function) noexcept {
        return self.callback_error_.guard(NGHTTP3_ERR_CALLBACK_FAILURE, std::forward<function_type>(function));
    }

    void publish_action(std::int64_t stream_id, http3_transport_action action, http3_error_code error, http3_transport_action_origin origin) {
        events_.push(http3_transport_action_event(static_cast<http_stream_id>(stream_id), action, error, origin));
    }

    [[nodiscard]] stream_state& ensure_stream(std::int64_t stream_id) {
        return *streams_.try_emplace(stream_id, stream_id).first;
    }

    [[nodiscard]] stream_state* find_stream(std::int64_t stream_id) noexcept {
        return streams_.find(stream_id);
    }

    [[nodiscard]] const stream_state* find_stream(std::int64_t stream_id) const noexcept {
        return streams_.find(stream_id);
    }

    [[nodiscard]] bool control_streams_bound() const noexcept {
        return control_stream_id_.has_value();
    }

    [[nodiscard]] bool can_send_datagram(http_stream_id stream_id) const noexcept {
        if (connection_error_ || !enable_h3_datagram_ || !peer_settings_ || !peer_settings_->h3_datagram_ || (stream_id & 3U) != 0) {
            return false;
        }
        const auto native_id = detail::try_http3_stream_id(stream_id);
        const auto* stream = native_id ? find_stream(*native_id) : nullptr;
        return stream && !stream->write_aborted();
    }

    void abandon_header_block(stream_state& stream) noexcept;
    [[nodiscard]] stream_state* stream_for_shutdown(std::int64_t stream_id);

    // --- inbound decoding & callbacks (http3_inbound.cpp) ---------------------
    struct open_stream_halves final {
        bool read_{false};
        bool write_{false};
    };

    void observe_field(stream_state& stream, http3_field_observation_phase phase, std::string_view name = {}, std::string_view value = {}) const noexcept;
    void reject_received_message(stream_state& stream);
    void report_unprocessed(stream_state& stream, open_stream_halves open_halves);
    [[nodiscard]] bool publish_received_response_head(stream_state& stream, detail::binary_response_head_decoder& decoder, bool stream_ended);
    void finalize_request_head_section(stream_state& stream, detail::binary_request_head_decoder& decoder, bool stream_ended);
    void report_goaway_unprocessed(std::int64_t goaway_id);
    [[nodiscard]] http3_transport_status publish_peer_termination(std::int64_t stream_id, std::optional<http3_error_code> peer_error, http3_transport_action action, open_stream_halves remaining_open);

    static int recv_settings_callback(nghttp3_conn*, const nghttp3_proto_settings* settings, void* user_data) noexcept;
    static int recv_data_callback(nghttp3_conn*, std::int64_t stream_id, const std::uint8_t* data, std::size_t size, void* user_data, void* stream_user_data) noexcept;
    static int deferred_consume_callback(nghttp3_conn*, std::int64_t stream_id, std::size_t bytes, void* user_data, void*) noexcept;
    int begin_section(std::int64_t stream_id, stream_state* stream, http3_field_section_kind kind) noexcept;
    static int begin_headers_callback(nghttp3_conn* connection, std::int64_t stream_id, void* user_data, void*) noexcept;
    static int begin_trailers_callback(nghttp3_conn* connection, std::int64_t stream_id, void* user_data, void*) noexcept;
    static int recv_header_callback(nghttp3_conn*, std::int64_t stream_id, std::int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t, void* user_data, void* stream_user_data) noexcept;
    static int end_headers_callback(nghttp3_conn*, std::int64_t stream_id, int fin, void* user_data, void* stream_user_data) noexcept;
    static int stop_sending_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept;
    static int reset_stream_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept;
    static int end_stream_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept;
    static int shutdown_callback(nghttp3_conn*, std::int64_t id, void* user_data) noexcept;
    static int recv_origin_callback(nghttp3_conn*, const std::uint8_t* origin, std::size_t size, void* user_data) noexcept;
    static int end_origin_callback(nghttp3_conn*, void* user_data) noexcept;
    static int stream_close_callback(nghttp3_conn*, std::uint32_t flags, std::int64_t stream_id, std::uint64_t receive_error, std::uint64_t send_error, void* user_data, void* stream_user_data) noexcept;

    // --- outbound submission & pull body (http3_submit.cpp) -------------------
    static int acked_stream_data_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t bytes, void* user_data, void* stream_user_data) noexcept;
    static nghttp3_ssize read_body_callback(nghttp3_conn*, std::int64_t, nghttp3_vec* vectors, std::size_t vector_count, std::uint32_t* flags, void*, void* stream_user_data) noexcept;

    struct head_content final {
        bool ends_with_head_;
        std::optional<std::uint64_t> content_length_{};
    };

    [[nodiscard]] http_submit_status submit_head(stream_state& stream, std::span<const nghttp3_nv> fields, head_content content);
    [[nodiscard]] http_submit_status submit_request_head(http_stream_id stream_id, const http_request_head_view& request, std::span<const http_header> offer = {});
    [[nodiscard]] tl::expected<stream_state*, http_response_head_error> response_submission_stream(http_stream_id stream_id, std::optional<http_status_code> final_status = std::nullopt) noexcept;
    [[nodiscard]] static http_response_head_error head_error_from(http_submit_status status) noexcept;
    [[nodiscard]] std::uint64_t outbound_field_limit() const noexcept;
    [[nodiscard]] std::optional<http_response_head_error> submit_final_response(stream_state& stream, const http_response& response, const detail::http_binary_response_head_plan& plan, std::optional<std::time_t> generated_date);
    enum class content_submission_block : std::uint8_t {
        closed,
        expectation_pending,
    };

    [[nodiscard]] tl::expected<stream_state*, content_submission_block> content_submission_stream(std::int64_t stream_id);
    [[nodiscard]] tl::expected<stream_state*, http_finish_status> finishable_stream(std::int64_t stream_id);
    [[nodiscard]] http_finish_status finish_status_from(int result) noexcept;
    [[nodiscard]] int resume_body_stream(stream_state& stream, bool resume_reader) noexcept;
    [[nodiscard]] http_finish_status end_body_stream(stream_state& stream);
    template <typename trailers_type>
    [[nodiscard]] http_finish_status submit_trailers(http_stream_id stream_id, const trailers_type& trailers);

    http_connection_role role_;
    detail::http_received_data_target::owner credit_ledger_;
    std::optional<detail::http_c_library_memory> owned_memory_;
    detail::http_c_library_memory* memory_{nullptr};
    nghttp3_mem memory_table_{};
    std::uint64_t max_field_section_size_;
    std::size_t max_stream_output_bytes_;
    bool enable_connect_protocol_;
    bool own_data_events_;
    bool enable_h3_datagram_;
    http_request_target_policy request_target_policy_;
    http3_field_observer field_observer_;
    void* observer_context_;
    std::optional<http3_peer_settings> peer_settings_;
    std::optional<http3_peer_settings> remembered_settings_;
    // nghttp3 copies the vector descriptor but borrows the bytes until deletion.
    std::unique_ptr<std::uint8_t[]> initial_origin_payload_;
    std::unique_ptr<nghttp3_conn, conn_deleter> connection_;
    detail::http3_raw_header_inspector raw_header_inspector_;
    detail::http_stream_event_queue<http3_event, http_stream_data_event, http3_goaway_event, http3_transport_action_event, http3_deferred_consume_event> events_;
    // The borrowed slots outlive all streams, including on connection failure.
    std::optional<detail::binary_header_decoder> inline_header_;
    std::optional<detail::binary_trailer_decoder> inline_trailers_;
    stream_table streams_;
    std::optional<std::int64_t> control_stream_id_;
    struct local_unidirectional_output final {
        std::int64_t id_{-1};
        std::uint64_t committed_unacked_{0};
    };
    std::array<local_unidirectional_output, 3> local_unidirectional_output_{};
    enum class output_kind : std::uint8_t {
        native,
        native_fin,
        origin,
    };
    struct output_offer final {
        std::int64_t id_;
        std::size_t bytes_;
        output_kind kind_;
    };
    std::optional<output_offer> output_offer_;
    fin_ready_list fin_ready_;
    detail::http_multiplex_progress_tracker progress_;
    std::optional<std::int64_t> input_stream_id_;
    std::vector<std::int64_t> deferred_read_shutdowns_;
    detail::http3_control_extension_output control_output_;
    std::optional<http_origin_advertisement> building_origins_;
    std::uint64_t building_origin_bytes_{0};
    std::uint64_t received_stream_progress_{0};
    std::size_t active_header_blocks_{0};
    std::optional<http3_error_code> connection_error_;
    detail::c_callback_failure_slot callback_error_;
    detail::http3_drain_state drain_;
    bool packet_input_{false};
    bool suppress_transport_callbacks_{false};
};

}  // namespace ruvia
