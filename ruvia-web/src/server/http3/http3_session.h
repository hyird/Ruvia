#pragma once

#if defined(RUVIA_ENABLE_HTTP3)

#include <array>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include <asio/ip/udp.hpp>
#include <ngtcp2/ngtcp2.h>
#include <openssl/ssl.h>

#include "context/context_access.h"
#include "context/http_request_admission.h"
#include "file/response_file.h"
#if defined(_WIN32)
#include "host/runtime_control.h"
#endif
#include "http3_datagram_queue.h"
#include "indexed_stream_table.h"
#include "routing/route_table.h"
#include "ruvia/http3_quic_connection.h"
#include "ruvia/http3_quic_tls.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/inbound_buffer_ops.h"
#include "server/http3/http3_endpoint.h"
#include "server/listener/server_listener.h"
#include "server/multiplexed/multiplexed_stream_state.h"
#include "transport/quic/http3_quic_driver.h"
#include "transport/tls/tls_server.h"

// One HTTP/3 connection on the worker that accepted it: its request streams,
// buffered response writer and QUIC/HTTP/3 session driver.
namespace ruvia::detail {

// Web-side state of one HTTP/3 request stream. The QUIC/HTTP/3 core owns
// framing, QPACK and flow control; to the request stream state shared with
// HTTP/2 this adds what HTTP/3 alone needs: the validated head it owns, a
// tunnel's stored HTTP Datagrams, dispatch deferred until the handshake
// completed (0-RTT), and the abort/close lifecycle of the QUIC stream.
class http3_stream final : public multiplexed_request_stream_state {
public:
    http3_stream(http_stream_request_head_event&& head, const route_table& routes, bool request_stream, inbound_buffer_account* inbound = nullptr) noexcept :
        multiplexed_request_stream_state(inbound),
        head_(std::move(head)),
        inbound_(inbound) {
        (void)select_route(routes, request_stream, head_);
    }

    [[nodiscard]] http_stream_id id() const noexcept {
        return head_.stream_id();
    }
    [[nodiscard]] const http_stream_request_head_event& head() const& noexcept RUVIA_LIFETIMEBOUND {
        return head_;
    }
    const http_stream_request_head_event& head() const&& = delete;
    void defer_dispatch() noexcept {
        dispatch_pending_ = true;
    }
    [[nodiscard]] bool dispatch_pending() const noexcept {
        return dispatch_pending_ && !dispatched();
    }

    // HTTP Datagrams of a tunnel (RFC 9297) waiting for its reader, their
    // heap capacity charged to the inbound budget like body storage. One that
    // does not fit -- the per-stream count, payload byte limit or budget -- is
    // dropped: RFC 9221 permits loss, and a datagram must never backpressure
    // reliable DATA.
    void store_datagram(std::string_view payload, std::size_t byte_limit) {
        if (!datagrams_.can_push(payload.size(), byte_limit)) {
            return;
        }
        inbound_buffer_reservation reservation(inbound_);
        try {
            // A datagram arrives whole. Precharge before copying, then
            // account for any capacity the string added beyond its size.
            if (payload.size() > std::string{}.capacity()) {
                reservation.resize_to(payload.size());
            }
            std::string owned(payload);
            reservation.resize_to(inbound_string_heap_bytes(owned));
            datagrams_.push(std::move(reservation), std::move(owned));
        } catch (const inbound_buffer_limit_error&) {
            // A lost datagram must not affect reliable DATA.
            return;
        }
        if (auto* stream_signal = signal()) {
            stream_signal->wake();
        }
    }
    // The same-worker reader takes over the charge before it can suspend.
    [[nodiscard]] std::optional<std::string> pop_datagram() noexcept {
        return datagrams_.take_payload();
    }

    // The handler finished or the stream was abandoned: body content and
    // stored datagrams go back to the inbound budget. True when receive
    // credit returned with them.
    bool discard_inbound() noexcept {
        datagrams_.clear();
        return discard_body();
    }

    // The request content ended (the peer's FIN, or no content at all).
    void mark_request_ended() noexcept {
        body_queue().mark_ended();
        mark_request_body_closed();
    }
    [[nodiscard]] bool request_ended() const noexcept {
        return body_queue().ended();
    }

    // The peer reset the stream, or this side did: no response byte may follow.
    void mark_aborted() noexcept {
        aborted_ = true;
        if (auto* stream_signal = signal()) {
            stream_signal->stop();
        }
    }
    [[nodiscard]] bool aborted() const noexcept {
        return aborted_;
    }
    // Counts the stream once toward the Rapid-Reset budget: false when the
    // peer's other direction already did.
    [[nodiscard]] bool note_peer_abandoned() noexcept {
        return !std::exchange(peer_abandoned_, true);
    }

    // The QUIC stream closed in both directions.
    void mark_closed() noexcept {
        closed_ = true;
    }
    [[nodiscard]] bool closed() const noexcept {
        return closed_;
    }

    // Track a terminal buffered write from head submission, not just once
    // its handler starts waiting: FIN may already have left by then.
    void begin_response_write() noexcept {
        response_write_pending_ = true;
    }
    [[nodiscard]] bool response_write_pending() const noexcept {
        return response_write_pending_;
    }
    void complete_response_write() noexcept {
        response_write_pending_ = false;
        wake_output_waiter();
    }

#if defined(_WIN32)
    // One receipt group per awaited response, not a worker round trip per
    // packet. The acceptor owns only receipts, never a pointer to the stream.
    struct datagram_writes final {
        explicit datagram_writes(const worker_ref& worker) :
            completion_(worker) {}
        runtime_control_completion completion_;
        std::size_t submitted_{};
    };
    std::unique_ptr<datagram_writes> writes_;
#endif

    void mark_handler_done() noexcept {
        handler_done_ = true;
    }
    [[nodiscard]] bool handler_done() const noexcept {
        return handler_done_;
    }

private:
    http_stream_request_head_event head_;
    inbound_buffer_account* inbound_;
    http3_datagram_queue<inbound_buffer_reservation> datagrams_;
    bool aborted_{false};
    bool closed_{false};
    bool peer_abandoned_{false};
    bool handler_done_{false};
    bool dispatch_pending_{false};
    bool response_write_pending_{false};
};

}  // namespace ruvia::detail

namespace ruvia {
class http_response;
class http_buffered_response_write_plan;
}  // namespace ruvia

namespace ruvia::detail {

class http3_stream;
class response_stream_state;
enum class http3_data_write_status : std::uint8_t {
    completed,
    // The stream was reset (by either side) or stopped.
    stream_aborted,
    // The connection ended.
    terminated,
};

// Submits all of `bytes` as DATA of a stream, at most the stream's output
// budget at a time (http3_connection::submit_data): when the budget is
// spent it waits for the peer's acknowledgements, timed by the session
// against write_timeout_. A Content-Length overrun throws std::length_error.
// A shared owner, when present, backs the entire view through this operation.
[[nodiscard]] task<http3_data_write_status> write_http3_stream_data(http3_session& session, http_stream_id stream_id, multiplexed_stream_signal& signal, std::string_view bytes, const shared_bytes* shared = nullptr);

// Writes a buffered or file response on one request stream: the head with its
// write plan's Content-Length, then the content within the stream's output
// budget. A file body is opened and validated before the head without being
// read; each later chunk is read only once output budget is free, at most that
// much, while holding one of multiplexed_file_read_slots through its submission. A
// stream it cannot complete is reset through the session.
class http3_buffered_response_writer final {
public:
    http3_buffered_response_writer(http3_session& session, response_file_io file_io);

    http3_buffered_response_writer(const http3_buffered_response_writer&) = delete;
    http3_buffered_response_writer& operator=(const http3_buffered_response_writer&) = delete;
    http3_buffered_response_writer(http3_buffered_response_writer&&) = delete;
    http3_buffered_response_writer& operator=(http3_buffered_response_writer&&) = delete;

    [[nodiscard]] bool try_write_prepared_sync(http_stream_id stream_id, http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status);
    [[nodiscard]] task<multiplexed_buffered_response_write_result> finish_remaining_body(http_stream_id stream_id, std::string_view remaining_body, http_status_code committed_status);
    [[nodiscard]] task<multiplexed_buffered_response_write_result> write(http_stream_id stream_id, http_response& response, http_buffered_response_write_plan write_plan, response_stream_state* state = nullptr);

private:
    [[nodiscard]] bool stream_ended(http_stream_id stream_id) noexcept;

    http3_session& session_;
    response_file_io file_io_;
    multiplexed_file_read_limiter file_reads_;
};

struct http3_worker_services;

// Per-stream DATA a connection holds between submission and the peer's
// acknowledgement (http3_quic_server_http_options::max_stream_output_bytes_).
inline constexpr std::size_t http3_stream_output_bytes = 256 * 1024;
// Largest UDP payload this server sends: fits a 1500-byte Ethernet MTU behind
// IPv6, UDP and common tunnel headers, without path MTU discovery.
inline constexpr std::size_t http3_max_datagram_bytes = 1350;

// One HTTP/3 connection on the worker that accepted it: its TLS session, its
// QUIC/HTTP/3 state (http3_quic_connection), its one QUIC timer, its writer
// and the dispatch of its request streams through the shared request spine
// (admission, routes, response tail), as the HTTP/2 session engine does.
//
// The endpoint feeds datagrams in with receive(); run() is the connection's
// task: it writes every datagram the connection produces, re-arms the timer to
// expiry(), and returns once the connection has ended and every handler has
// finished. All of it runs on the owning worker.
//
// Lifecycle: open -> (graceful drain on the request cap or a connection
// timeout: shutdown-notice GOAWAY, a bounded round trip, final GOAWAY,
// CONNECTION_CLOSE(H3_NO_ERROR) once no stream is left) -> closing period
// (RFC 9000 §10.2, three probe timeouts absorbing late packets) -> ended. A
// worker stop, eviction or a timeout past its grace ends it at once with
// CONNECTION_CLOSE(H3_NO_ERROR).
class http3_session final {
public:
    // Accepts the connection the client Initial `initial` opens (RFC 9000
    // §7.2): a server connection ID owned by this worker, the client's chosen
    // ID as original_destination_connection_id.
    http3_session(http3_endpoint& endpoint, connection_slot slot, const ngtcp2_pkt_hd& initial, const asio::ip::udp::endpoint& remote, const ngtcp2_cid& original_dcid, std::optional<ngtcp2_cid> retry_scid, std::span<const std::uint8_t> retry_token, connection_lifecycle lifecycle);
    ~http3_session();

    http3_session(const http3_session&) = delete;
    http3_session& operator=(const http3_session&) = delete;
    http3_session(http3_session&&) = delete;
    http3_session& operator=(http3_session&&) = delete;

    // One datagram for this connection, from `remote`.
    void receive(std::span<const std::byte> datagram, const asio::ip::udp::endpoint& remote, const asio::ip::udp::endpoint& local, std::uint32_t interface_index) noexcept;
    [[nodiscard]] task<void> run();
    // Ends the connection now: CONNECTION_CLOSE(H3_NO_ERROR), streams
    // cancelled, no closing period. The scanner's close action.
    void close_now() noexcept;

    // Stream I/O for the response writers, the streaming sink and the request
    // body reader of this connection's handlers.
    [[nodiscard]] http3_connection& codec() noexcept {
        return connection_->http3();
    }
    [[nodiscard]] http3_buffered_response_writer& writer() & noexcept RUVIA_LIFETIMEBOUND {
        return buffered_response_writer_;
    }
    [[nodiscard]] http3_stream* find_stream(http_stream_id stream_id) noexcept;
    // Queues the stream's output for the writer.
    void wake_writer() noexcept;
    // Abandons both directions of a request stream (RFC 9114 §4.1.1) and
    // stops every wait of its handler.
    void reset_stream(http_stream_id stream_id, http3_error_code error) noexcept;
    [[nodiscard]] const worker_ref& worker() const noexcept;
    [[nodiscard]] std::string_view remote_address() const& noexcept RUVIA_LIFETIMEBOUND {
        return remote_address_;
    }
    std::string_view remote_address() const&& = delete;
    [[nodiscard]] http3_quic_status submit_datagram(http_stream_id stream_id, std::span<const std::byte> payload);

private:
    using http3_stream_table = indexed_stream_table<http_stream_id, http3_stream>;

    enum class lifecycle_type : std::uint8_t {
        open,
        // The QUIC connection closed (either side, or idle): late packets
        // are absorbed until the closing period elapses.
        closing,
        ended,
    };

    static bool new_connection_id(quic_cid& cid, http3_quic_stateless_reset_token& token, std::size_t size, void* user_data) noexcept;
    static bool remove_connection_id(const quic_cid& cid, void* user_data) noexcept;

    [[nodiscard]] static quic_timestamp now() noexcept;
    [[nodiscard]] http3_quic_path path(const asio::ip::udp::endpoint& remote) const noexcept;
    [[nodiscard]] bool register_connection_id(const quic_cid& cid);
    void unregister_connection_ids() noexcept;

    // Connection events.
    void drain_events() noexcept;
    void fail_connection(std::exception_ptr failure) noexcept;
    void dispatch_events();
    void start_application();
    void on_request_head(http_stream_request_head_event& event);
    void on_data(http_stream_data_event& event);
    void on_datagram(const http3_datagram_event& event);
    void on_message_end(http_stream_message_end_event& event);
    void on_tunnel_end(const http_stream_tunnel_end_event& tunnel_end);
    void on_stream_end(http_stream_id stream_id);
    void on_stream_abort(const http3_transport_action_event& event) noexcept;
    void on_stream_close(const http_stream_closed_event& event) noexcept;
    void wake_output_waiters() noexcept;

    // Requests.
    [[nodiscard]] bool admit_stream(http_stream_id stream_id);
    [[nodiscard]] task<void> dispatch_one(http_stream_id stream_id);
    void finish_stream_handler(http_stream_id stream_id) noexcept;
    void remove_stream_if_done(http_stream_id stream_id) noexcept;
    void set_inactivity_phase() noexcept;
    void expire_stream_deadlines(std::int64_t now_ms) noexcept;

    // Output and timers.
    [[nodiscard]] task<void> flush();
    void arm_timer() noexcept;
    void timer_fired(worker_timer_status outcome) noexcept;
    void enter_closing() noexcept;
    void terminate(std::error_code error) noexcept;

    // Graceful drain (RFC 9114 §5.2).
    void request_drain() noexcept;
    void begin_drain();
    void arm_drain_timer() noexcept;
    void drain_timer_expired() noexcept;
    void finish_drain_if_ready() noexcept;

    http3_endpoint& endpoint_;
    const http3_worker_services& services_;
    connection_slot slot_;
    connection_lifecycle connection_lifecycle_;
    // connection_info::connection_id() of this connection.
    std::uint64_t connection_id_;
    asio::ip::udp::endpoint local_;
    // The actual destination address of the Initial, including wildcard-bound
    // listeners. TLS identity selection borrows this stable address.
    asio::ip::address tls_local_address_;
    asio::ip::udp::endpoint remote_;
    // The sender of the datagram being read, for its ngtcp2 path.
    asio::ip::udp::endpoint path_remote_;
    asio::ip::udp::endpoint path_local_;
    std::uint32_t path_interface_index_;
    std::string remote_address_;
    // Present only with a tls_client_hello_ observer; tls_ borrows it, so
    // it is declared before tls_.
    std::optional<tls_client_hello_observation> client_hello_;
    // Keys this connection holds in the endpoint's table.
    std::vector<http3_cid_key> connection_ids_;
    http3_quic_tls_session tls_;
    // Destroyed first: ngtcp2 still references the TLS objects above.
    std::optional<http3_quic_connection> connection_;
    std::array<std::byte, http3_max_datagram_bytes> datagram_bytes_{};
    std::string client_certificate_;
    std::optional<tls_served_certificate> served_certificate_;
    inbound_buffer_account inbound_buffers_;
    std::optional<connection_context_services> base_services_;
    http_request_admission_policy admission_policy_;
    multiplexed_session_termination termination_;
    worker_signal write_signal_;
    worker_signal handler_finished_;
    // Declared after the inbound buffers their bodies borrow.
    http3_stream_table streams_;
    http3_buffered_response_writer buffered_response_writer_;
    std::size_t active_handler_tasks_{0};
    std::size_t accepted_request_heads_{0};
    // Rapid Reset (CVE-2023-44487), as HTTP/2 counts it: request streams the
    // peer abandoned against responses this connection completed.
    std::uint64_t peer_reset_streams_{0};
    std::uint64_t completed_responses_{0};
    std::size_t tunnel_streams_{0};
    lifecycle_type lifecycle_{lifecycle_type::open};
    std::optional<connection_scanner::phase> inactivity_phase_{};
    bool drain_begun_{false};
    // A writer pass completed after the final GOAWAY was queued, so the
    // drain's CONNECTION_CLOSE no longer overtakes it.
    bool final_goaway_flushed_{false};
    bool datagram_output_blocked_{false};
    // The deadline the expiry timer is armed for, in ngtcp2 time.
    ngtcp2_tstamp armed_expiry_{UINT64_MAX};
    connection_scanner::entry scanner_entry_;
    std::optional<connection_scanner::guard> scanner_guard_;
    connection_scanner::periodic_check_registration scanner_checks_;
    // Declared last: unregistered before the state their completions touch.
    multiplexed_drain_timer drain_timer_;
    worker_timer_registration timer_;
};

}  // namespace ruvia::detail

#endif
