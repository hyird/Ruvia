#pragma once

#if defined(RUVIA_ENABLE_HTTP2)

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/ip/tcp.hpp>

#include "context/context_access.h"
#include "file/response_file.h"
#include "routing/route_table.h"
#include "ruvia/detail/indexed_stream_table.h"
#include "ruvia/http2_connection.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_wait.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/worker_connections.h"
#include "server/multiplexed/multiplexed_session_dispatch.h"
#include "server/multiplexed/multiplexed_stream_state.h"

// Internal declarations shared by the HTTP/2 server session translation units:
//   - http2_stream_io.cpp: DATA output budget, send-window waits, buffered/file
//     response writer, and streaming body/response/tunnel adapters
//   - http2_session.cpp: session lifecycle, protocol event loop, stream
//     admission/dispatch, and socket reader/writer coroutines
namespace ruvia::detail {

inline constexpr std::size_t http2_data_output_credit_bytes = 16 * 1024;
inline constexpr std::size_t http2_data_output_credit_slots = 4;

// Streams of one connection that may open or read a file body on the blocking
// pool at once. The rest wait holding no read buffer and no pool task. Equal
// to the DATA output credit slots: more concurrent reads could not be
// submitted any sooner.
inline constexpr std::size_t http2_file_read_slots = http2_data_output_credit_slots;

// Four frame-sized DATA reservations bound encoded DATA at 64 KiB per
// connection through socket completion. HTTP/2 control frames have independent
// protocol output storage and are deliberately not included in this bound.
class http2_data_output_budget final {
public:
    explicit http2_data_output_budget(const worker_ref& worker_value);
    http2_data_output_budget(worker_ref&&) = delete;
    http2_data_output_budget(const worker_ref&&) = delete;
    http2_data_output_budget(const http2_data_output_budget&) = delete;
    http2_data_output_budget& operator=(const http2_data_output_budget&) = delete;

    // Only waiting admission is scoped here. A granted slot belongs to the
    // session ledger until its queued and in-flight bytes have drained.
    class admission_wait final {
    public:
        explicit admission_wait(http2_data_output_budget& budget) noexcept :
            budget_(budget) {}
        admission_wait(const admission_wait&) = delete;
        admission_wait& operator=(const admission_wait&) = delete;
        admission_wait(admission_wait&&) = delete;
        admission_wait& operator=(admission_wait&&) = delete;
        ~admission_wait() {
            leave_wait();
        }

        [[nodiscard]] bool try_acquire(http_stream_id stream_id) noexcept;

    private:
        void leave_wait() noexcept;

        http2_data_output_budget& budget_;
        bool waiting_{false};
    };

    // A terminal response waits for a prefix of the entire wire output,
    // independently of the DATA reservations (HEAD may need none). The
    // coroutine owns this node and unlinks it on reset or session shutdown.
    class response_write_wait final {
    public:
        response_write_wait(http2_data_output_budget& budget, const ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal& signal) noexcept;
        response_write_wait(const response_write_wait&) = delete;
        response_write_wait& operator=(const response_write_wait&) = delete;
        ~response_write_wait();

        [[nodiscard]] bool pending() const noexcept {
            return queued_;
        }
        [[nodiscard]] bool written() const noexcept {
            return written_;
        }

    private:
        friend class http2_data_output_budget;
        friend class intrusive_waiter_fifo<response_write_wait>;

        http2_data_output_budget& budget_;
        multiplexed_stream_signal& signal_;
        http_stream_id stream_id_;
        std::size_t end_offset_;
        response_write_wait* previous_{};
        response_write_wait* next_{};
        bool queued_{};
        bool written_{};
    };

    void reset_pending_write(http_stream_id stream_id) noexcept;
    void begin_socket_write(std::size_t bytes) noexcept {
        in_flight_bytes_ = bytes;
    }
    [[nodiscard]] bool socket_write_in_flight() const noexcept {
        return in_flight_bytes_ != 0;
    }

    [[nodiscard]] bool try_acquire(http_stream_id stream_id, bool counted_waiter) noexcept;
    [[nodiscard]] std::size_t try_acquire_up_to(http_stream_id stream_id, std::size_t max_slots) noexcept;
    void commit_acquired_slots(http_stream_id stream_id, std::size_t acquired_slots, std::size_t consumed_bytes) noexcept;

    [[nodiscard]] worker_signal::wait_operation wait() & {
        return changed_.wait();
    }
    worker_signal::wait_operation wait() && = delete;

    void release(http_stream_id stream_id) noexcept;
    void note_data_output(http_stream_id stream_id, std::size_t bytes_value) noexcept;

    // Stream removal is not evidence that serialized DATA crossed the socket.
    void release_and_reconcile(http_stream_id stream_id, const ruvia::http2_connection& connection) noexcept;
    void reconcile(const ruvia::http2_connection& connection, bool socket_write_completed) noexcept;

    void wake() noexcept {
        changed_.notify();
    }

private:
    // Admission synchronously submits or releases its reservation before
    // yielding. Each byte is then either queued in the core or held by the writer.
    struct credit_progress final {
        std::size_t queued_{};
        std::size_t in_flight_{};
    };

    void clear(std::size_t i) noexcept;

    worker_signal changed_;
    std::array<http_stream_id, http2_data_output_credit_slots> held_{};
    std::array<credit_progress, http2_data_output_credit_slots> progress_{};
    std::array<bool, http2_data_output_credit_slots> cancelled_{};
    std::array<std::uint8_t, http2_data_output_credit_slots> admission_order_{};
    std::size_t admission_order_size_{0};
    std::size_t waiting_streams_{0};
    std::size_t written_bytes_{};
    std::size_t in_flight_bytes_{};
    intrusive_waiter_fifo<response_write_wait> write_waiters_;
};

// Only pushes have a parent. A completed response may leave the peer's
// request half open until the handler finishes reading it.
class http2_sans_io_stream_runtime final : public multiplexed_request_stream_state {
public:
    http2_sans_io_stream_runtime(http_stream_request_head_event&& head, multiplexed_session& session, http_stream_id push_parent) noexcept :
        multiplexed_request_stream_state(std::move(head), session),
        push_parent_(push_parent) {
        if (push_parent_ != 0) {
            publish_trailers();
        }
    }

    [[nodiscard]] http_stream_id push_parent() const noexcept {
        return push_parent_;
    }
    void mark_response_ended() noexcept {
        response_ended_ = true;
    }
    [[nodiscard]] bool response_ended() const noexcept {
        return response_ended_;
    }

private:
    http_stream_id push_parent_;
    bool response_ended_{false};
};

using http2_stream_table = indexed_stream_table<http_stream_id, http2_sans_io_stream_runtime>;

// Wait for payload window availability. Input processing wakes the Web-owned
// signal even when SETTINGS/WINDOW_UPDATE produces no application event.
// Stream existence, abort and session end are re-checked after every wake.
// The session resets a stream whose wait outlasts write_timeout_ (Pingora
// bounds the h2 capacity wait by its write timeout), which ends it as aborted.
[[nodiscard]] task<bool> await_http2_send_window(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal* signal, const bool* aborted = nullptr);

enum class http2_stream_data_write_status : std::uint8_t {
    completed,
    local_aborted,
    session_terminated,
    peer_closed,
    invalid_state,
    content_length_exceeded,
};

// Submits caller-owned input with a credit-sized payload allowance, retaining
// each unconsumed suffix until window and output credit are available.
// An empty END_STREAM takes no output credit but, like any DATA frame, waits
// for both send windows to be positive. The caller keeps bytes alive.
[[nodiscard]] task<http2_stream_data_write_status> write_http2_stream_data(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal* signal, worker_signal& write_signal, http2_data_output_budget& output_budget, std::string_view bytes, http_stream_end end_stream, const bool* aborted = nullptr);

class http2_sans_io_session_engine;

// Non-transport HTTP/2 buffered/file response driver. The session template owns
// socket reads/writes and event dispatch; this object owns the single response
// commit, DATA backpressure, the file body (through response_file_source), and
// the typed terminal result chain. Keeping it non-template compiles that policy
// once for plain and TLS sessions. A stream it cannot complete is reset through
// the owning session's single reset entry point.
//
// A file body is validated before HEADERS without being read. Each later
// chunk is read only after the peer granted send window, at most that much,
// while holding one of http2_file_read_slots through its DATA submission.
class http2_buffered_response_writer final {
public:
    http2_buffered_response_writer(http2_sans_io_session_engine& session, ruvia::http2_connection& connection, http2_stream_table& stream_runtimes, worker_signal& write_signal, http2_data_output_budget& output_budget, response_file_io file_io);

    http2_buffered_response_writer(const http2_buffered_response_writer&) = delete;
    http2_buffered_response_writer& operator=(const http2_buffered_response_writer&) = delete;
    http2_buffered_response_writer(http2_buffered_response_writer&&) = delete;
    http2_buffered_response_writer& operator=(http2_buffered_response_writer&&) = delete;

    [[nodiscard]] bool try_write_prepared_sync(http_stream_id stream_id, http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status);
    [[nodiscard]] task<multiplexed_buffered_response_write_result> finish_remaining_body(http_stream_id stream_id, std::string_view remaining_body, http_status_code committed_status);
    [[nodiscard]] task<multiplexed_buffered_response_write_result> write(http_stream_id stream_id, http_response& response, http_buffered_response_write_plan write_plan, response_stream_state* state = nullptr);

private:
    struct stream_adapter;

    [[nodiscard]] task<http2_stream_data_write_status> write_data(http_stream_id stream_id, std::string_view chunk, http_stream_end end_stream);
    void finish_final_data_write(http_stream_id stream_id, http2_stream_data_write_status result_value) noexcept;
    [[nodiscard]] bool try_submit_memory_body_sync(http_stream_id stream_id, std::string_view& body);
    [[nodiscard]] bool stream_ended(http_stream_id stream_id) const noexcept;
    void wake_writer() noexcept;

    http2_sans_io_session_engine& session_;
    ruvia::http2_connection& connection_;
    http2_stream_table& stream_runtimes_;
    worker_signal& write_signal_;
    http2_data_output_budget& output_budget_;
    response_file_io file_io_;
    multiplexed_file_read_limiter file_reads_;
};

// One owner for the TCP/TLS reader, writer, and request tasks. The reader
// closes admission and joins all children before releasing the connection.
class http2_sans_io_session_engine final {
public:
    template <typename stream_type>
    [[nodiscard]] static task<http_connection_close> run(stream_type& stream, const route_table& routes, http2_sans_io_session_context context_value, std::string_view initial_bytes);

    http2_sans_io_session_engine(const http2_sans_io_session_engine&) = delete;
    http2_sans_io_session_engine& operator=(const http2_sans_io_session_engine&) = delete;
    http2_sans_io_session_engine(http2_sans_io_session_engine&&) = delete;
    http2_sans_io_session_engine& operator=(http2_sans_io_session_engine&&) = delete;

    void set_inactivity_phase() noexcept;
    void wake_writer() noexcept;
    void terminate(std::error_code error) noexcept;
    // The one way a stream is reset outside the protocol's own event
    // handling: queue RST_STREAM, stop the stream's waiters, release its DATA
    // budget and wake the writer. A RST_STREAM that cannot be queued would
    // leave the peer's stream open and counted against its concurrency limit,
    // so that failure terminates the session.
    void reset_stream_no_throw(http_stream_id stream_id, http2_error_code error) noexcept;
    void mark_stream_response_ended(http_stream_id stream_id) noexcept {
        if (auto* runtime = stream_runtimes_.find(stream_id)) {
            runtime->mark_response_ended();
        }
    }

private:
    http2_sans_io_session_engine(asio::ip::tcp::socket& socket, const route_table& routes, const http2_sans_io_session_context& context_value);

    template <typename stream_type>
    [[nodiscard]] task<void> write_loop(stream_type& stream);
    void take_output(std::string& output);
    void note_output_progress(std::string_view batch, std::size_t written) noexcept;
    // A clean peer end queues the final GOAWAY before the writer exits.
    void peer_input_ended() noexcept;
    [[nodiscard]] http2_feed_status feed_read(std::string_view bytes);
    void drain_events();
    void on_message_head(http_stream_request_head_event& message_head);
    void on_stream_closed(const http_stream_closed_event& stream_closed) noexcept;
    struct dispatch_adapter;
    [[nodiscard]] bool push_request(const http2_sans_io_stream_runtime& parent, http_request_head_view request);
    [[nodiscard]] bool open_stream(http_stream_request_head_event&& head, http_stream_id push_parent = 0);
    void finish_stream_handler(http2_sans_io_stream_runtime& stream) noexcept;
    // Scanner tick: resets each stream whose request body outlasted
    // request_body_timeout_ / body_completion_timeout_, or whose send-window
    // wait outlasted write_timeout_. Other streams are unaffected.
    void expire_stream_deadlines(std::int64_t now_ms) noexcept;
    void request_drain() noexcept;
    void begin_drain() noexcept;
    void arm_drain_timer() noexcept;
    void drain_timer_expired() noexcept;
    void finish_drain_if_ready() noexcept;

    asio::ip::tcp::socket& socket_;
    multiplexed_session session_;
    connection_context_services base_services_;
    ruvia::http2_connection connection_;
    worker_signal write_signal_;
    http2_data_output_budget output_budget_;
    std::size_t batch_frame_{};
    std::size_t batch_written_{};
    http2_stream_table stream_runtimes_;
    http2_buffered_response_writer buffered_response_writer_;
    bool write_failed_{};
    bool drain_finished_{};
    bool has_pushed_streams_{};
    // The phase last given to the scanner entry. Re-entering it would renew
    // the inactivity clock (set_phase() is activity); only feed_read() decides
    // which input does.
    std::optional<connection_scanner::phase> inactivity_phase_;
    // Scanner tick (per-stream deadlines) and drain callback.
    connection_scanner::periodic_check_registration scanner_checks_;
    // Declared last: destroyed (and so unregistered) before the state its
    // completion touches.
    multiplexed_drain_timer drain_timer_;
};

// Streaming request-body reader for the sans-I/O session; the body_reader facade wraps
// it for handler consumption.
class http2_sans_io_request_body_reader final : public multiplexed_request_body_reader_base<http2_sans_io_request_body_reader> {
public:
    static constexpr const char* terminated_error_message = "HTTP/2 connection ended during body read";
    static constexpr const char* reset_error_message = "HTTP/2 request stream reset during body read";

    // continue_output is non-null when the request carries a pending
    // 100-continue expectation: the first read sends it, as the HTTP/1 reader
    // does, so an unread content never prompts the client to send it.
    http2_sans_io_request_body_reader(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_request_stream_state& state, multiplexed_stream_signal& signal, worker_signal& write_signal, http_interim_response_output* continue_output) noexcept;

private:
    friend class multiplexed_request_body_reader_base<http2_sans_io_request_body_reader>;

    [[nodiscard]] bool stream_aborted() const noexcept;
    void on_credit_returned() noexcept;

    ruvia::http2_connection& connection_;
    http_stream_id stream_id_;
    worker_signal& write_signal_;
};

class http2_sans_io_response_stream_sink final : public multiplexed_response_stream_sink_base<http2_sans_io_response_stream_sink, http2_sans_io_stream_runtime> {
public:
    http2_sans_io_response_stream_sink(ruvia::http2_connection& connection, http_stream_id stream_id, http2_sans_io_stream_runtime& stream_runtime, worker_signal& write_signal, multiplexed_stream_signal& stream_signal, http2_data_output_budget& output_budget, http2_buffered_response_writer& buffered_writer, http_known_method request_method, worker_codecs& codecs, http_response_coding_selection response_coding, const compression_config* compression) noexcept;

    [[nodiscard]] task<multiplexed_buffered_response_write_result> write_response(http_response& response, http_buffered_response_write_plan plan);
    [[nodiscard]] task<void> await_response_write();

private:
    friend class multiplexed_response_stream_sink_base<http2_sans_io_response_stream_sink, http2_sans_io_stream_runtime>;

    static constexpr const char* terminated_error_message = "HTTP/2 connection ended during response stream";
    static constexpr const char* sleep_terminated_error_message = "HTTP/2 connection ended during sleep";
    static constexpr const char* reset_error_message = "HTTP/2 response stream reset";
    static constexpr const char* sleep_reset_error_message = "HTTP/2 response stream reset during sleep";

    [[nodiscard]] bool stream_aborted() const noexcept;
    void wake_writer() noexcept;
    [[nodiscard]] http_response_stream_commit_plan submit_streaming_head(http_response&& response, http_response_trailer_intent trailer_intent);
    [[nodiscard]] task<std::size_t> await_send_capacity();
    [[nodiscard]] task<http2_stream_data_write_status> write_encoded_data(std::string_view chunk, const shared_bytes*);
    void check_encoded_data_write(http2_stream_data_write_status status);
    [[nodiscard]] task<void> finish_stream_response(const http_response_trailer_section& trailer_section);

    ruvia::http2_connection& connection_;
    http_stream_id stream_id_;
    worker_signal& write_signal_;
    http2_data_output_budget& output_budget_;
    http2_buffered_response_writer& buffered_writer_;
};

// Duplex CONNECT transport driven by one HTTP/2 session reader and writer.
// Queued input retains its receive-window credit until the application consumes it.
class http2_sans_io_tunnel_transport final : public multiplexed_tunnel_transport_base<http2_sans_io_tunnel_transport> {
public:
    http2_sans_io_tunnel_transport(http2_sans_io_session_engine& engine, ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_request_body_queue& body_queue, multiplexed_stream_signal& signal, worker_signal& write_signal, http2_data_output_budget& output_budget) noexcept;

    [[nodiscard]] task<std::error_code> write_bytes(std::string_view bytes_value, http_stream_end disposition);

    // Malformed received data is a stream error of type PROTOCOL_ERROR
    // (RFC 9113 section 8.1.1); any other abort cancels the stream.
    void abort(duplex_abort_mode mode = duplex_abort_mode::normal) noexcept;

private:
    friend class multiplexed_tunnel_transport_base<http2_sans_io_tunnel_transport>;

    void require_live() const;
    [[nodiscard]] bool receive_ended() const noexcept;
    void wake_writer() noexcept;

    http2_sans_io_session_engine& engine_;
    ruvia::http2_connection& connection_;
    http_stream_id stream_id_;
    worker_signal& write_signal_;
    http2_data_output_budget& output_budget_;
    bool aborted_{false};
};

}  // namespace ruvia::detail

#endif
