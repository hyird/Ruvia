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
#include "multiplexed/http_binary_connection.h"
#include "multiplexed/http_binary_message.h"
#include "multiplexed/http_binary_stream.h"
#include "multiplexed/http_c_library_memory.h"
#include "multiplexed/http_received_data_target.h"
#include "multiplexed/http_stream_event_queue.h"
#include "ruvia/byte_view.h"
#include "ruvia/detail/http_multiplexed_stream_access.h"
#include "ruvia/detail/indexed_stream_table.h"
#include "ruvia/http3_connection.h"
#include "ruvia/http_field_section_budget.h"
#include "ruvia/http_header.h"
#include "ruvia/http_message.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request_head_view.h"
#include "ruvia/http_response_head_error.h"
#include "ruvia/http_status.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/quic_varint.h"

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

}  // namespace ruvia::detail

namespace ruvia {

class http3_connection::impl final {
public:
    // nghttp3 pull scheduling only. The message owns DATA admission and EOF.
    enum class reader_phase : std::uint8_t {
        ready,
        stalled,
        trailers,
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

    enum class stream_disposition : std::uint8_t {
        normal,
        rejected_message,
        rejected_datagram,
        rejected_request,
        incomplete_request,
        cancelled_request,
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
        detail::binary_stream_state message_;
        std::optional<http_stream_close_source> abort_source_;
        // The native callbacks can finish a section after its decoder was abandoned.
        std::optional<http_field_section> decoding_section_;
        reader_phase reader_{reader_phase::ready};
        write_phase write_phase_{write_phase::open};
        stream_disposition disposition_{stream_disposition::normal};
        bool early_data_{false};
        // Response HEADERS and request-scoped Datagrams can arrive in either order.
        bool response_started_{false};
        // QUIC FIN can precede HTTP message completion while QPACK is blocked.
        bool received_fin_{false};
        // nghttp3 can retain a complete response past QUIC retirement.
        bool transport_retired_{false};

        // The first abort owns the close source, even if QUIC later reports
        // an error on the opposite half or echoes a local cancellation.
        bool note_abort(http_stream_close_source source) noexcept {
            if (abort_source_) {
                return false;
            }
            abort_source_ = source;
            return true;
        }
        [[nodiscard]] bool write_aborted() const noexcept {
            return write_phase_ == write_phase::aborted;
        }
        [[nodiscard]] bool read_open_on_transport() const noexcept {
            return !received_fin_ && message_.read_open();
        }
        [[nodiscard]] bool write_open_on_transport() const noexcept {
            return !write_aborted() && write_phase_ != write_phase::fin_committed;
        }
        [[nodiscard]] bool can_report_unprocessed() const noexcept {
            return message_.head_submitted() && message_.read_open() && !response_started_;
        }
        [[nodiscard]] bool unprocessed() const noexcept {
            return disposition_ == stream_disposition::unprocessed;
        }
        [[nodiscard]] std::optional<http3_error_code> rejection_error() const noexcept {
            if (disposition_ == stream_disposition::cancelled_request) {
                return http3_error_code::request_cancelled;
            }
            if (disposition_ == stream_disposition::rejected_request) {
                return http3_error_code::request_rejected;
            }
            if (disposition_ == stream_disposition::incomplete_request) {
                return http3_error_code::request_incomplete;
            }
            if (disposition_ == stream_disposition::rejected_datagram) {
                return http3_error_code::datagram_error;
            }
            return disposition_ == stream_disposition::rejected_message ? std::optional{http3_error_code::message_error} : std::nullopt;
        }
    };

    using stream_table = detail::indexed_stream_table<std::int64_t, stream_state>;

    // RFC 9000 §2.1, RFC 9114 §4.1: request IDs cannot be reused. Clients
    // record submission or earlier termination, servers record retirement.
    // In-order IDs need only the high-water mark.
    class request_id_history final {
    public:
        [[nodiscard]] std::optional<std::size_t> available_slot(std::int64_t id) const noexcept;
        [[nodiscard]] std::optional<std::size_t> prepare(std::int64_t id);
        void commit(std::int64_t id, std::size_t index) noexcept;
        [[nodiscard]] bool record(std::int64_t id);

    private:
        struct gap final {
            std::int64_t first_;
            std::int64_t last_;
        };
        std::int64_t next_{0};
        std::vector<gap> gaps_;
    };

    struct conn_deleter final {
        void operator()(nghttp3_conn* conn) const noexcept {
            nghttp3_conn_del(conn);
        }
    };

    [[nodiscard]] static std::unique_ptr<impl> create(const detail::http3_engine_options& options, const http3_codec_options& codec);
    impl(const detail::http3_engine_options& options, const http3_codec_options& codec, std::size_t origin_bytes);
    [[nodiscard]] http3_wire_settings wire_settings() const noexcept;
    ~impl();
    impl(const impl&) = delete;
    impl& operator=(const impl&) = delete;

    // --- lifecycle & status mapping (http3_connection.cpp) --------------------
    [[nodiscard]] http3_transport_result fail(http3_error_code error) noexcept;
    [[nodiscard]] http3_transport_result fail(int library_error) noexcept;
    [[nodiscard]] http3_transport_result submit_final_goaway();
    [[nodiscard]] http3_transport_result reply_to_goaway();
    void extend_client_stream_limit(std::uint64_t limit) noexcept {
        raw_header_inspector_.extend_client_stream_limit(limit);
        nghttp3_conn_set_max_client_streams_bidi(connection_.get(), raw_header_inspector_.client_stream_limit());
    }
    [[nodiscard]] http3_transport_status transport_status_from(int result) noexcept;
    struct stream_halves final {
        bool read_{false};
        bool write_{false};
    };
    [[nodiscard]] tl::expected<std::int64_t, http3_transport_status> transport_stream_id(http_stream_id stream_id, stream_halves required) const noexcept {
        if (connection_error_) {
            return tl::unexpected(http3_transport_status::closed);
        }
        const auto native_id = detail::try_http3_stream_id(stream_id);
        if (!native_id) {
            return tl::unexpected(http3_transport_status::invalid_state);
        }
        // RFC 9000 §2.1: QUIC checks direction on the wire. Reporting a
        // nonexistent half to the codec is a transport API error, not H3.
        if ((stream_id & 2U) != 0) {
            const bool local = (stream_id & 1U) == (role_ == http_connection_role::client ? 0U : 1U);
            if (local ? required.read_ : required.write_) {
                return tl::unexpected(http3_transport_status::invalid_state);
            }
        }
        return *native_id;
    }
    [[nodiscard]] bool accept_peer_stream(std::int64_t stream_id) noexcept {
        // No extension for server-initiated bidirectional streams (RFC 9114 §6.1).
        if (role_ == http_connection_role::client && (stream_id & 3) == 1) {
            (void)fail(http3_error_code::stream_creation_error);
            return false;
        }
        return true;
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
    void mark_stream_write_aborted(stream_state& stream) noexcept {
        discard_output_offer(stream.id_);
        set_write_phase(stream, write_phase::aborted);
        // QUIC can still own buffers published before the reset request.
        // Only discard DATA that has never been handed to nghttp3.
        stream.body_.discard_unprovided();
    }
    void mark_stream_read_aborted(stream_state& stream) noexcept {
        abandon_header_block(stream);
        stream.message_.abort_read();
        raw_header_inspector_.abort_stream_read(stream.id_);
    }
    struct stream_shutdown final {
        std::int64_t id_;
        stream_halves halves_;
    };
    [[nodiscard]] http3_transport_result apply_shutdown(std::int64_t id, stream_halves halves);
    void abort_stream(stream_state& stream, stream_halves halves);
    void refund_if_complete(const stream_state& stream) noexcept;
    [[nodiscard]] bool accept_peer_abort(std::int64_t id, stream_state* stream) noexcept;
    [[nodiscard]] http_submit_status submit_status_from(int result) noexcept;
    void throw_if_no_memory(int result);
    void rethrow_callback_error();

    template <typename function_type>
    static int callback_guard(impl& self, function_type&& function) noexcept {
        return self.callback_error_.guard(NGHTTP3_ERR_CALLBACK_FAILURE, std::forward<function_type>(function));
    }

    // QUIC delivered the entire input before nghttp3 invokes callbacks. A
    // stream may not yet be bound, or QPACK may resume it on a later input.
    [[nodiscard]] bool received_fin(std::int64_t id, const stream_state* stream) const noexcept {
        return (input_.id_ == id && input_.fin_) || (stream && stream->received_fin_);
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
        const auto& settings = peer_settings_ ? peer_settings_ : remembered_settings_;
        if (connection_error_ || !local_settings_.enable_h3_datagram_ || !settings_output_.sent() || !settings || !settings->h3_datagram_ || (stream_id & 3U) != 0) {
            return false;
        }
        const auto native_id = detail::try_http3_stream_id(stream_id);
        const auto* stream = native_id ? find_stream(*native_id) : nullptr;
        return stream && stream->write_open_on_transport() && stream->message_.can_send_datagram();
    }

    // Admission already checked the ID, settings and Datagram semantics.
    // A local finish bars new submissions, but QUIC can still send queued
    // datagrams until FIN. A rejected CONNECT or reset invalidates them.
    [[nodiscard]] bool can_flush_datagram(http_stream_id stream_id) const noexcept {
        const auto* stream = find_stream(static_cast<std::int64_t>(stream_id));
        return !connection_error_ && stream && stream->write_open_on_transport() && (!stream->message_.received_head() || stream->message_.tunnel_established());
    }

    void abandon_header_block(stream_state& stream) noexcept;
    void retire_stream(std::int64_t stream_id) noexcept;
    [[nodiscard]] stream_state* stream_for_shutdown(std::int64_t stream_id);

    // --- inbound decoding & callbacks (http3_inbound.cpp) ---------------------
    void reject_received_message(stream_state& stream, http3_error_code error = http3_error_code::message_error, bool fin = false);
    void note_response(stream_state& stream) noexcept;
    [[nodiscard]] bool peer_rejected_request(const stream_state* stream, http3_error_code error) const noexcept {
        return role_ == http_connection_role::client && stream && error == http3_error_code::request_rejected && stream->can_report_unprocessed();
    }
    void report_unprocessed(stream_state& stream);
    void report_goaway_unprocessed(std::int64_t goaway_id);
    [[nodiscard]] http3_transport_status shutdown_stream(std::int64_t stream_id, std::optional<http3_error_code> peer_error, http3_transport_action action);

    static int recv_settings_callback(nghttp3_conn*, const nghttp3_proto_settings* settings, void* user_data) noexcept;
    static int recv_data_callback(nghttp3_conn*, std::int64_t stream_id, const std::uint8_t* data, std::size_t size, void* user_data, void* stream_user_data) noexcept;
    static int deferred_consume_callback(nghttp3_conn*, std::int64_t stream_id, std::size_t bytes, void* user_data, void*) noexcept;
    int begin_section(std::int64_t stream_id, stream_state* stream, http_field_section kind) noexcept;
    static int begin_headers_callback(nghttp3_conn* connection, std::int64_t stream_id, void* user_data, void*) noexcept;
    static int begin_trailers_callback(nghttp3_conn* connection, std::int64_t stream_id, void* user_data, void*) noexcept;
    static int recv_header_callback(nghttp3_conn*, std::int64_t stream_id, std::int32_t, nghttp3_rcbuf* name, nghttp3_rcbuf* value, std::uint8_t, void* user_data, void* stream_user_data) noexcept;
    static int end_headers_callback(nghttp3_conn*, std::int64_t stream_id, int fin, void* user_data, void* stream_user_data) noexcept;
    static int stop_sending_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept;
    static int reset_stream_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t error, void* user_data, void*) noexcept;
    static int end_stream_callback(nghttp3_conn*, std::int64_t stream_id, void* user_data, void* stream_user_data) noexcept;
    static int shutdown_callback(nghttp3_conn*, std::int64_t id, void* user_data) noexcept;
    static int stream_close_callback(nghttp3_conn*, std::uint32_t flags, std::int64_t stream_id, std::uint64_t receive_error, std::uint64_t send_error, void* user_data, void* stream_user_data) noexcept;

    // --- outbound submission & pull body (http3_submit.cpp) -------------------
    static int acked_stream_data_callback(nghttp3_conn*, std::int64_t stream_id, std::uint64_t bytes, void* user_data, void* stream_user_data) noexcept;
    static nghttp3_ssize read_body_callback(nghttp3_conn*, std::int64_t, nghttp3_vec* vectors, std::size_t vector_count, std::uint32_t* flags, void*, void* stream_user_data) noexcept;

    using outbound_fields = detail::http_binary_field_section<nghttp3_nv, NGHTTP3_NV_FLAG_NEVER_INDEX, NGHTTP3_NV_FLAG_NO_COPY_NAME>;

    // RFC 9000 §19.8 limits the whole stream, not just DATA. Even with
    // a single DATA frame at this scale, its type and length cost 1 + 8
    // bytes. HEADERS needs at least a type, length, two QPACK prefix bytes
    // and one byte each for a mandatory pseudo-field and Content-Length.
    static constexpr std::uint64_t max_data_length = quic_varint_max - (1 + 8) - (2 + 2 + 2);
    [[nodiscard]] std::uint64_t outbound_field_limit() const noexcept;
    [[nodiscard]] http_submit_status submit_request_head(http_stream_id stream_id, const http_request_head_view& request, std::span<const http_header> offer = {});
    [[nodiscard]] tl::expected<stream_state*, http_response_head_error> response_submission_stream(http_stream_id stream_id) noexcept;
    [[nodiscard]] tl::expected<void, http_response_head_error> submit_interim_fields(stream_state& stream, std::span<const nghttp3_nv> fields);
    [[nodiscard]] tl::expected<void, http_response_head_error> submit_response_fields(stream_state& stream, std::span<const nghttp3_nv> fields, http_stream_end end_stream);
    [[nodiscard]] tl::expected<void, http_response_head_error> response_head_result(int result);
    void schedule_response(stream_state& stream, const std::optional<http_priority_fields>& overrides);
    [[nodiscard]] stream_state* find_outbound_stream(http_stream_id stream_id) noexcept;
    [[nodiscard]] int resume_body_stream(stream_state& stream) noexcept;
    [[nodiscard]] http_finish_status end_body_stream(stream_state& stream, std::span<const nghttp3_nv> trailers = {});

    http_connection_role role_;
    detail::http_received_data_target::owner credit_ledger_;
    detail::http_c_library_memory memory_;
    nghttp3_mem memory_table_{};
    const http3_settings local_settings_;
    const http3_observers observers_;
    bool enable_connect_protocol_;
    bool own_data_events_;
    std::optional<http3_wire_settings> peer_settings_;
    std::optional<http3_wire_settings> remembered_settings_;
    // nghttp3 copies the vector descriptor but borrows the bytes until deletion.
    std::unique_ptr<std::uint8_t[]> initial_origin_payload_;
    std::unique_ptr<nghttp3_conn, conn_deleter> connection_;
    detail::http3_raw_header_inspector raw_header_inspector_;
    detail::http_stream_event_queue<http3_event, http_stream_data_event, http3_goaway_event, http3_transport_action_event, http3_deferred_consume_event> events_;
    // The borrowed slots outlive all streams, including on connection failure.
    std::optional<detail::binary_header_decoder> inline_header_;
    std::optional<detail::binary_trailer_decoder> inline_trailers_;
    stream_table streams_;
    request_id_history request_ids_;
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
    struct stream_input final {
        std::int64_t id_{-1};
        bool fin_{false};
    };
    stream_input input_;
    std::vector<stream_shutdown> deferred_shutdowns_;
    detail::http3_control_extension_output control_output_;
    // RFC 9297 §2.1.1: track the first control frame, not later ORIGIN
    // or PRIORITY_UPDATE frames that might share its output buffers.
    struct settings_output final {
        void offer(const http3_stream_output& output) noexcept;
        [[nodiscard]] bool sent() const noexcept {
            return header_integers_ == 0 && pending_ == 0;
        }

        detail::http3_varint_reader integer_;
        std::size_t pending_{0};
        unsigned header_integers_{3};  // stream type, frame type, frame length
    } settings_output_;
    std::uint64_t received_stream_progress_{0};
    std::size_t active_header_blocks_{0};
    std::optional<http3_error_code> connection_error_;
    detail::c_callback_failure_slot callback_error_;
    detail::http_drain_state drain_;
    detail::http_stream_reset_budget reset_budget_;
    // Response streams can retire or finish out of order before a peer GOAWAY.
    std::int64_t highest_response_id_{-1};
    bool request_ids_exhausted_{false};
    bool packet_input_{false};
    bool suppress_transport_callbacks_{false};
};

}  // namespace ruvia
