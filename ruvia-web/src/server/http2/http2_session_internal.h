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
#include "routing/route_table.h"
#include "ruvia/detail/indexed_stream_table.h"
#include "ruvia/http2_connection.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_wait.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/worker_connections.h"
#include "server/multiplexed/multiplexed_response_output.h"
#include "server/multiplexed/multiplexed_session_dispatch.h"
#include "server/multiplexed/multiplexed_stream_state.h"
#include "transport/inbound_buffer.h"

// Internal declarations shared by the HTTP/2 server session translation units:
//   - http2_stream_io.cpp: DATA reservations, send-window waits, socket
//     receipts, and the body and tunnel adapters
//   - http2_session.cpp: session lifecycle, protocol event loop, stream
//     admission/dispatch, and socket reader/writer coroutines
namespace ruvia::detail {

inline constexpr std::size_t http2_data_output_credit_bytes = 16 * 1024;
inline constexpr std::size_t http2_data_output_credit_slots = 4;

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

    // A wait counts toward fairness but never reserves a slot across a
    // suspension or while the application decides what to write.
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

        [[nodiscard]] bool ready(http_stream_id stream_id) noexcept;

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

    [[nodiscard]] bool eligible(http_stream_id stream_id, bool counted_waiter) const noexcept;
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

private:
    http_stream_id push_parent_;
};

using http2_stream_table = indexed_stream_table<http_stream_id, http2_sans_io_stream_runtime>;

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
    struct dispatch_adapter;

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
    void on_stream_closed(const http_stream_closed_event<http2_error_code>& stream_closed) noexcept;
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

class http2_sans_io_tunnel_transport;

struct http2_sans_io_session_engine::dispatch_adapter final {
    using body_reader_type = http2_sans_io_request_body_reader;
    using tunnel_transport_type = http2_sans_io_tunnel_transport;
    using error_type = http2_error_code;
    static constexpr auto cancel_code = error_type::cancel;

    http2_sans_io_session_engine& engine_;
    http2_sans_io_stream_runtime& stream_;

    [[nodiscard]] http2_connection& codec() const noexcept {
        return engine_.connection_;
    }
    void emplace_body_reader(std::optional<body_reader_binding<body_reader_type>>& storage, http_interim_response_output* continue_output) const {
        storage.emplace(engine_.base_services_.worker(), codec(), stream_.id(), stream_, *stream_.signal(), engine_.write_signal_, continue_output);
    }
    static bool submit_push(void* raw, http_request_head_view request);
    static bool advertise_service(void* raw, std::string_view value);
    void reset_stream(error_type code) const noexcept {
        engine_.reset_stream_no_throw(stream_.id(), code);
    }
    [[nodiscard]] bool stream_aborted() const noexcept {
        // Normal END_STREAM can retire the codec stream before its batch
        // crosses the socket. Only a reset or shutdown interrupts that wait.
        return stream_.signal()->stopped() || (!stream_.response_ended() && codec().stream_aborted(stream_.id()));
    }
    void finish() const noexcept {
        engine_.finish_stream_handler(stream_);
    }

    [[nodiscard]] std::size_t available_send_capacity() const noexcept;
    [[nodiscard]] task<std::size_t> await_send_capacity(bool payload = true) const;
    [[nodiscard]] http_data_submit_result submit_data(const multiplexed_data& data) const;
    [[nodiscard]] task<void> await_response_write() const;
};

// Duplex CONNECT transport driven by one HTTP/2 session reader and writer.
// Queued input retains its receive-window credit until the application consumes it.
class http2_sans_io_tunnel_transport final : public multiplexed_tunnel_transport_base<http2_sans_io_tunnel_transport> {
public:
    explicit http2_sans_io_tunnel_transport(http2_sans_io_session_engine::dispatch_adapter& io) noexcept;

private:
    friend class multiplexed_tunnel_transport_base<http2_sans_io_tunnel_transport>;

    static constexpr auto malformed_code = http2_error_code::protocol_error;
    void require_live() const;

    http2_sans_io_session_engine::dispatch_adapter& io_;
};

}  // namespace ruvia::detail

#endif
