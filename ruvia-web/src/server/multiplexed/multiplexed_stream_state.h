#pragma once

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

#include "context/response_send_tracker.h"
#include "file/response_file.h"
#include "routing/route_table.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_status.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "ruvia/worker_wait.h"
#include "server/connection/connection_scanner.h"

namespace ruvia {
class http_io_buffer;
class http_response;
struct server_config;
}  // namespace ruvia

// Lightweight per-stream and per-session state declarations shared by HTTP/2
// and HTTP/3 server sessions. Protocol-dependent CRTP I/O bases and dispatch
// templates live in multiplexed_session_dispatch.h.
namespace ruvia::detail {

class context_services;
struct http_request_admission_policy;
class http_response_tail;
struct response_file_io;
class response_file_source;

// The session already owns and counts the dispatch task. Defer before
// materializing request views so peer events can advance without borrowing them.
class multiplexed_dispatch_turn final {
public:
    explicit multiplexed_dispatch_turn(const worker_ref& worker_value);
    multiplexed_dispatch_turn(worker_ref&&) = delete;
    multiplexed_dispatch_turn(const worker_ref&&) = delete;
    multiplexed_dispatch_turn(const multiplexed_dispatch_turn&) = delete;
    multiplexed_dispatch_turn& operator=(const multiplexed_dispatch_turn&) = delete;
    multiplexed_dispatch_turn(multiplexed_dispatch_turn&&) = delete;
    multiplexed_dispatch_turn& operator=(multiplexed_dispatch_turn&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready();
    void await_suspend(std::coroutine_handle<> continuation) noexcept;
    void await_resume() const noexcept {}

private:
    const worker_ref& worker_;
    bool started_{false};
};

struct multiplexed_inactivity_state final {
    bool peer_settings_received_;
    bool header_block_in_progress_;
    bool stream_active_;
    bool tunnel_active_;
};

// Inactivity belongs to the connection; request bodies and output waits have
// independent per-stream deadlines.
[[nodiscard]] connection_scanner::phase multiplexed_inactivity_phase(multiplexed_inactivity_state state) noexcept;

// Updates the cached inactivity phase and notifies `scanner_entry` only when
// the phase changes so re-entering the same phase never renews the clock.
void update_multiplexed_inactivity_phase(std::optional<connection_scanner::phase>& cached_phase, connection_scanner::entry& scanner_entry, multiplexed_inactivity_state state) noexcept;

class multiplexed_request_body_deadline final {
public:
    void open(std::int64_t now_ms) noexcept;
    void progress(std::int64_t now_ms) noexcept;
    void close() noexcept;
    [[nodiscard]] bool overdue(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) const noexcept;

private:
    std::int64_t opened_ms_{0};
    std::int64_t progress_ms_{0};
    bool open_{false};
};

// Product limit on a drain's wait between the shutdown-notice GOAWAY and the
// final one (a request cap or a connection timeout; a stop closes at once).
inline constexpr std::chrono::milliseconds multiplexed_drain_round_trip_bound{std::chrono::seconds(1)};

enum class multiplexed_stream_deadline_expiry : std::uint8_t {
    none,
    request_body,
    output_wait,
};

// A timeout drain must end the connection at its bound; an ordinary drain only
// finalizes GOAWAY. Protocol owners keep their own wake/close ordering.
class multiplexed_drain_timer final {
public:
    using drain_callback = void (*)(void*) noexcept;

    void request_timeout() noexcept {
        timeout_drain_ = true;
    }
    [[nodiscard]] bool needed(bool terminated, bool final_boundary) const noexcept;
    void mark_expired() noexcept {
        expired_ = timeout_drain_;
    }
    [[nodiscard]] bool expired() const noexcept {
        return expired_;
    }
    void cancel() noexcept;

    void arm(const worker_ref& worker_value, std::chrono::milliseconds bound, void* context, drain_callback on_expired, drain_callback on_failure) noexcept;
    void request_timeout_drain(function_ref<void() noexcept> begin_drain, function_ref<void() noexcept> finish_if_ready) noexcept;
    void arm_if_needed(const worker_ref& worker_value, bool terminated, bool final_boundary, std::chrono::milliseconds bound, void* context, drain_callback on_expired, drain_callback on_failure) noexcept;

    // Handles expiry of the drain round-trip timer: finishes the protocol
    // GOAWAY boundary, wakes the writer, marks timeout expiry, and checks
    // whether the connection can now conclude its drain. `finish_protocol`
    // returns false when it already terminated the session.
    void finish_expired_drain(bool open, bool terminated, function_ref<bool() noexcept> finish_protocol, function_ref<void() noexcept> wake_writer, function_ref<void() noexcept> finish_if_ready) noexcept;
    void finish_if_ready(bool ready_to_finish, bool all_drained, function_ref<void() noexcept> on_clean_finish, function_ref<void() noexcept> on_timeout_finish) noexcept;

private:
    bool timeout_drain_{false};
    bool expired_{false};
    // Unregister before the state captured by its completion can retire.
    worker_timer_registration timer_;
};

// Connection-owned terminal state shared by every Web capability derived from
// one multiplexed HTTP/2 or HTTP/3 session. Stream waits that must end on
// termination combine their own stop token with token().
class multiplexed_session_termination final {
public:
    multiplexed_session_termination() noexcept = default;
    multiplexed_session_termination(const multiplexed_session_termination&) = delete;
    multiplexed_session_termination& operator=(const multiplexed_session_termination&) = delete;

    [[nodiscard]] bool terminated() const noexcept {
        return static_cast<bool>(error_);
    }

    [[nodiscard]] std::error_code error() const noexcept {
        return error_;
    }

    [[nodiscard]] bool terminate(std::error_code error) noexcept;

    // Allocated on first use; already stopped once the session terminated.
    [[nodiscard]] stop_token token();

private:
    std::error_code error_;
    std::optional<stop_source> stop_source_;
};

// The one asynchronous wake primitive of a dispatched multiplexed stream. Body
// readers and writers waiting for send window or output budget share it and
// always re-check their own readiness after a wake.
class multiplexed_stream_signal final {
public:
    // The stream can survive dispatch (QUIC ACKs and late resets). Transport
    // completions must not keep a pointer into the retired request frame.
    class observation_scope final {
    public:
        observation_scope(multiplexed_stream_signal& signal, response_send_tracker& tracker) noexcept :
            signal_(signal) {
            signal_.tracker_ = &tracker;
        }
        observation_scope(const observation_scope&) = delete;
        observation_scope& operator=(const observation_scope&) = delete;
        ~observation_scope() {
            signal_.tracker_ = nullptr;
        }

    private:
        multiplexed_stream_signal& signal_;
    };

    [[nodiscard]] response_send_tracker& tracker() const noexcept {
        return *tracker_;
    }
    void note_response_body_written(std::size_t bytes) noexcept {
        if (tracker_) {
            tracker_->written(bytes);
        }
    }

    class output_wait_guard final {
    public:
        explicit output_wait_guard(multiplexed_stream_signal& signal) noexcept;
        ~output_wait_guard() noexcept;
        output_wait_guard(const output_wait_guard&) = delete;
        output_wait_guard& operator=(const output_wait_guard&) = delete;

    private:
        multiplexed_stream_signal& signal_;
        response_send_tracker::interval elapsed_;
    };

    // Spans one write operation (one DATA or datagram submission call) across
    // all of its output waits: write_completion_timeout_ bounds the call from
    // its start, and progress between waits renews only the per-wait
    // write_timeout_ clock. Operations do not nest.
    class output_operation_guard final {
    public:
        explicit output_operation_guard(multiplexed_stream_signal& signal) noexcept;
        ~output_operation_guard() noexcept;
        output_operation_guard(const output_operation_guard&) = delete;
        output_operation_guard& operator=(const output_operation_guard&) = delete;

    private:
        multiplexed_stream_signal& signal_;
    };

    multiplexed_stream_signal(const worker_ref& worker_value, multiplexed_session_termination& termination);
    multiplexed_stream_signal(worker_ref&&, multiplexed_session_termination&) = delete;

    void wake() noexcept;
    // The stream ended abnormally (peer reset, local reset): every wait ends.
    void stop() noexcept;

    [[nodiscard]] bool stopped() const noexcept {
        return stopped_ || termination_.terminated();
    }

    [[nodiscard]] const stop_token& combined_stop_token(const stop_token& base_token) noexcept;
    [[nodiscard]] static const stop_token* resolve_combined_stop_token(void* raw, const stop_token& base_token) noexcept;

    [[nodiscard]] bool terminated() const noexcept {
        return termination_.terminated();
    }

    [[nodiscard]] std::error_code terminal_error() const noexcept {
        return termination_.error();
    }

    [[nodiscard]] multiplexed_session_termination& termination() & noexcept RUVIA_LIFETIMEBOUND {
        return termination_;
    }
    multiplexed_session_termination& termination() && = delete;

    // Spans one whole wait for peer window / acknowledgements to free output
    // capacity; the connection scanner times it with output_wait_expired().
    void set_waiting_output(bool waiting) noexcept;

    [[nodiscard]] bool waiting_output() const noexcept {
        return waiting_output_;
    }

    // True once per wait, in the scanner's clock, when the wait has been
    // observed for `inactivity` (write_timeout_) or its operation has run for
    // `completion` (write_completion_timeout_). The first observation starts
    // the wait clock; a wait outside any operation is its own operation.
    [[nodiscard]] bool output_wait_expired(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) noexcept;

    [[nodiscard]] worker_signal::wait_operation wait() {
        return signal_.wait();
    }

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return signal_.worker();
    }
    const worker_ref& worker() const&& = delete;

private:
    worker_signal signal_;
    multiplexed_session_termination& termination_;
    response_send_tracker* tracker_{};
    std::optional<stop_source> stop_source_;
    std::optional<stop_token> combined_token_;
    bool stopped_{false};
    bool waiting_output_{false};
    bool output_wait_expired_{false};
    std::optional<std::int64_t> output_wait_observed_ms_;
    std::optional<std::int64_t> output_operation_started_ms_;
    stop_registration parent_stop_{};
};

enum class multiplexed_body_store_status : std::uint8_t {
    stored,
    too_large,
    backlog_overflow,
    buffer_limit,
};

// Request content of one multiplexed stream that already crossed the protocol
// core's event boundary and waits for a suspended route handler: a streamed
// body or tunnel bytes. The core owns framing and flow-control debt; this
// queue owns the bytes, charged to the connection's inbound budget, and the
// receive credit they hold until the handler consumed them. Pending DATA is
// concatenated so each frame is copied once; pop() swaps the pending buffer
// aside so a later enqueue cannot invalidate the borrowed view.
class multiplexed_request_body_queue final {
public:
    explicit multiplexed_request_body_queue(inbound_buffer_account* inbound = nullptr) noexcept;

    // Never too_large: the total limit belongs to the stream. Credit moves in
    // only after the append succeeded; otherwise it stays with the caller,
    // whose token returns it.
    [[nodiscard]] multiplexed_body_store_status enqueue_bounded(std::string_view bytes, http_received_data_credit&& credit, std::size_t backlog_limit);

    // Adopts an already-owned byte vector without copying when the queue is
    // empty and its heap capacity fits the inbound buffer budget.
    [[nodiscard]] multiplexed_body_store_status enqueue_bounded(std::vector<std::byte>&& owned_bytes, http_received_data_credit&& credit, std::size_t backlog_limit);

    // The consumer finished with the active view: its storage (beyond a small
    // retained capacity) and its credit return. True when credit returned, so
    // the caller can let the writer send it.
    bool release_active() noexcept;

    // The request content ended: the peer's end of stream was delivered, or
    // there never was content. The core's own receive state can run ahead of
    // event delivery within one input batch, so readers end on this flag.
    void mark_ended() noexcept {
        ended_ = true;
    }

    [[nodiscard]] bool ended() const noexcept {
        return ended_;
    }

    // Every queued byte as one view, valid until the next pop() or
    // release_active(); it keeps its credit until then.
    [[nodiscard]] std::string_view pop() &;
    std::string_view pop() && = delete;

    // Unlike pop(), copying into a tunnel's read window does not publish a
    // view. Keep the bytes and their receive credit queued until it succeeds.
    [[nodiscard]] bool append_queued(http_io_buffer& buffer, inbound_buffer_reservation* reservation, function_ref<void() noexcept> wake_writer);

    [[nodiscard]] std::size_t queued_bytes() const noexcept;

    // Moves queued bytes into `target`/`reservation` (zero-copy swap when
    // `target` is empty on the same account and queued storage is a string;
    // retiring append otherwise) and returns both active and queued credit.
    [[nodiscard]] bool transfer_queued(std::string& target, inbound_buffer_reservation& reservation, function_ref<void() noexcept> wake_writer);

    // Every queued byte as storage the consumer owns from here on; its credit
    // returns now.
    [[nodiscard]] std::string take_queued();

    // Drops the content no consumer has taken and returns every credit. The
    // active chunk stays: the reader's last view borrows it until its next
    // read starts (body_reader::read).
    void discard_unread() noexcept;

    // No consumer is left.
    bool discard() noexcept;

private:
    struct charged_chunk final {
        explicit charged_chunk(inbound_buffer_account* inbound = nullptr) noexcept;

        [[nodiscard]] bool empty() const noexcept;
        [[nodiscard]] std::size_t size() const noexcept;
        [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND;
        std::string_view view() const&& = delete;
        void append(std::string_view bytes);
        void merge_credit(http_received_data_credit&& incoming);
        void clear_retaining_small() noexcept;
        void discard_bytes() noexcept;

        // Credit is declared first so byte storage and its reservation are
        // destroyed before return-window side effects run.
        std::optional<http_received_data_credit> credit_{};
        inbound_buffer_reservation reservation_{};
        std::variant<std::string, std::vector<std::byte>> storage_{std::in_place_type<std::string>};
    };

    charged_chunk queued_;
    charged_chunk active_;
    bool ended_{false};
};

// Web-side state every HTTP/2 and HTTP/3 request stream keeps: the route it
// resolved to, the request content as that route consumes it (buffered whole
// and borrowed by the request at dispatch, or queued for a streaming reader
// or tunnel), the trailers, the priority, the body failure its response
// reports, the request-body deadline, and the wake/stop signal of its
// dispatched handler. Each protocol's stream type adds its request head and
// its own lifecycle flags.
class multiplexed_request_stream_state {
public:
    multiplexed_request_stream_state(const multiplexed_request_stream_state&) = delete;
    multiplexed_request_stream_state& operator=(const multiplexed_request_stream_state&) = delete;

    [[nodiscard]] http_request_trailers& trailers() & noexcept RUVIA_LIFETIMEBOUND {
        return trailers_;
    }
    http_request_trailers& trailers() && = delete;
    void publish_trailers() noexcept {
        trailers_published_ = true;
    }
    [[nodiscard]] const bool& trailers_published() const& noexcept RUVIA_LIFETIMEBOUND {
        return trailers_published_;
    }
    const bool& trailers_published() const&& = delete;
    [[nodiscard]] std::optional<http_priority> priority() const noexcept {
        return priority_;
    }
    void set_priority(std::optional<http_priority> priority) noexcept {
        priority_ = priority;
    }

    void mark_body_failure(http_request_body_failure failure) noexcept {
        if (!body_failure_.has_value()) {
            body_failure_ = failure;
        }
    }
    [[nodiscard]] const std::optional<http_request_body_failure>& body_failure() const& noexcept RUVIA_LIFETIMEBOUND {
        return body_failure_;
    }
    const std::optional<http_request_body_failure>& body_failure() const&& = delete;

    void note_response_body_written(std::size_t bytes) noexcept {
        if (signal_) {
            signal_->note_response_body_written(bytes);
        }
    }

    void mark_response_committed() noexcept {
        response_committed_ = true;
    }
    [[nodiscard]] bool response_committed() const noexcept {
        return response_committed_;
    }

    // Route captures borrow the stream's final head. Even a short path may
    // change address when its string moves into the stream.
    [[nodiscard]] bool select_route(const route_table& routes, bool request_stream, const http_stream_request_head_event& head) noexcept;
    [[nodiscard]] bool route_selected() const noexcept {
        return route_selected_;
    }
    [[nodiscard]] const route_resolution& resolution() const& noexcept RUVIA_LIFETIMEBOUND {
        return resolution_;
    }
    const route_resolution& resolution() const&& = delete;

    [[nodiscard]] bool allows_tunnel_data(bool request_stream) const noexcept;

    // Non-CONNECT heads dispatch immediately. Record a declared oversize
    // before dispatch; consuming queued DATA never replenishes this limit.
    void prepare_request_body(const http_stream_request_snapshot& head, const http_request_admission_policy& policy, std::int64_t now_ms) noexcept;

    // One DATA chunk of the request body. Every stream queues the bytes with
    // their receive-window credit until the reader takes them. Credit not moved
    // from stays with the caller, whose token returns it.
    [[nodiscard]] multiplexed_body_store_status store_body(std::string_view data, http_received_data_credit&& credit, std::size_t backlog_limit);
    [[nodiscard]] multiplexed_body_store_status store_body(std::vector<std::byte>&& owned_data, http_received_data_credit&& credit, std::size_t backlog_limit);

    [[nodiscard]] multiplexed_request_body_queue& body_queue() & noexcept RUVIA_LIFETIMEBOUND {
        return body_queue_;
    }
    multiplexed_request_body_queue& body_queue() && = delete;
    [[nodiscard]] const multiplexed_request_body_queue& body_queue() const& noexcept RUVIA_LIFETIMEBOUND {
        return body_queue_;
    }
    const multiplexed_request_body_queue& body_queue() const&& = delete;

    // The failed stream will not deliver any more content. Preserve whatever
    // active chunk the reader still borrows.
    void discard_unread_body() noexcept;

    // No handler borrows the content any more (it finished, or never ran):
    // credit for content received but never read returns so a stopped reader
    // cannot strand connection-level credit. True when any credit returned.
    bool discard_body() noexcept;

    // Null when the route is not selected yet or the stream was dispatched.
    [[nodiscard]] multiplexed_stream_signal* begin_dispatch(const worker_ref& worker_value, multiplexed_session_termination& termination);
    multiplexed_stream_signal* begin_dispatch(worker_ref&&, multiplexed_session_termination&) = delete;
    [[nodiscard]] bool dispatched() const noexcept {
        return signal_.has_value();
    }
    [[nodiscard]] multiplexed_stream_signal* signal() & noexcept RUVIA_LIFETIMEBOUND {
        return signal_ ? &*signal_ : nullptr;
    }
    multiplexed_stream_signal* signal() && = delete;
    [[nodiscard]] const multiplexed_stream_signal* signal() const& noexcept RUVIA_LIFETIMEBOUND {
        return signal_ ? &*signal_ : nullptr;
    }
    const multiplexed_stream_signal* signal() const&& = delete;
    // Output capacity may have returned: a handler waiting for it retries.
    void wake_output_waiter() noexcept;

    // `now_ms` is the time of the read that carried the DATA.
    void note_request_body_progress(std::int64_t now_ms) noexcept;
    void mark_request_body_closed() noexcept;
    // The request body is still open and went `inactivity` without DATA, or
    // `completion` since it opened (request_body_timeout_ and
    // body_completion_timeout_).
    [[nodiscard]] bool request_body_overdue(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) const noexcept;

    // The session counts its tunnel streams as it marks them.
    void mark_tunnel() noexcept {
        tunnel_ = true;
    }
    [[nodiscard]] bool tunnel() const noexcept {
        return tunnel_;
    }

protected:
    explicit multiplexed_request_stream_state(inbound_buffer_account* inbound) noexcept;
    ~multiplexed_request_stream_state() = default;

private:
    http_request_trailers trailers_;
    std::optional<http_priority> priority_{};
    route_resolution resolution_{};
    multiplexed_request_body_queue body_queue_;
    std::size_t remaining_body_bytes_{0};
    std::optional<multiplexed_stream_signal> signal_;
    std::optional<http_request_body_failure> body_failure_{};
    multiplexed_request_body_deadline request_body_deadline_;
    bool route_selected_{false};
    bool tunnel_{false};
    bool response_committed_{false};
    bool trailers_published_{false};
};

// Checks per-stream request body and output-wait deadlines for one scanner tick.
[[nodiscard]] multiplexed_stream_deadline_expiry check_multiplexed_stream_deadlines(multiplexed_request_stream_state& stream, std::int64_t now_ms, const server_config& server) noexcept;

// Streams of one multiplexed connection that may open or read a file body on
// the blocking pool at once; the rest wait holding no read buffer and no pool
// task.
inline constexpr std::size_t multiplexed_file_read_slots = 4;

struct multiplexed_buffered_response_write_result final {
    // The final status, once the response head was submitted.
    std::optional<http_status_code> committed_status_{};
    // Why a file body failed. Without committed_status_ nothing of the
    // response was sent and the stream still awaits one.
    std::optional<response_file_failure> file_failure_{};
};

class multiplexed_file_read_limiter final {
public:
    class slot final {
    public:
        slot(slot&& other) noexcept;
        ~slot() noexcept;

        slot(const slot&) = delete;
        slot& operator=(const slot&) = delete;
        slot& operator=(slot&&) = delete;

    private:
        friend class multiplexed_file_read_limiter;

        explicit slot(multiplexed_file_read_limiter& owner) noexcept :
            owner_(&owner) {}

        multiplexed_file_read_limiter* owner_;
    };

    explicit multiplexed_file_read_limiter(std::size_t max_slots) noexcept :
        max_slots_(max_slots) {}
    multiplexed_file_read_limiter(const multiplexed_file_read_limiter&) = delete;
    multiplexed_file_read_limiter& operator=(const multiplexed_file_read_limiter&) = delete;

    // Admission and its return obligation travel as one move-only value.
    [[nodiscard]] task<std::optional<slot>> acquire(multiplexed_stream_signal& signal);

    [[nodiscard]] task<std::optional<multiplexed_buffered_response_write_result>> open_file_body(std::optional<response_file_source>& source, const http_response& response, bool send_body, const response_file_io& file_io, multiplexed_stream_signal& signal);

private:
    struct waiter;
    void wake_next() noexcept;
    intrusive_waiter_fifo<waiter> waiters_;
    std::size_t max_slots_;
    std::size_t active_{0};
};

[[nodiscard]] bool finish_multiplexed_advertisement_submit(http_submit_status status, const char* invalid_message, function_ref<void() noexcept> notify);

[[nodiscard]] task<http_response> respond_http_request_body_failure(const route_table& routes, const http_request& request, http_request_body_failure failure, const context_services& services, http_response_tail& tail);

// Stores one DATA chunk of a request body that is still wanted and applies
// the outcome, alike for HTTP/2 and HTTP/3. A streamed backlog past its bound
// cancels the stream. Content past the body limit or the inbound buffer
// budget fails the body: the response reports it (413, or 503 for the
// budget), or the stream is cancelled once a response was committed. The
// host operations:
//   cancel_stream() noexcept: resets a stream that cannot report the failure;
//   wake_writer() noexcept: lets the writer send returned credit.
void store_multiplexed_request_body_chunk(multiplexed_request_stream_state& stream, http_stream_data_event& event, std::size_t backlog_limit, function_ref<void() noexcept> cancel_stream, function_ref<void() noexcept> wake_writer);

// Queues the bytes of an accepted tunnel for its reader, alike for HTTP/2 and
// HTTP/3. The tunnel has no response left to report a backlog or inbound
// budget overflow, so `cancel_stream() noexcept` resets the stream as
// cancelled rather than truncating the byte stream.
void store_multiplexed_tunnel_bytes(multiplexed_request_stream_state& stream, http_stream_data_event& event, std::size_t backlog_limit, function_ref<void() noexcept> cancel_stream);

}  // namespace ruvia::detail

#endif
