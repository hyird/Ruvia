#pragma once

#if defined(RUVIA_ENABLE_HTTP2) || defined(RUVIA_ENABLE_HTTP3)

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "context/http_request_admission.h"
#include "context/response_send_tracker.h"
#include "file/response_file.h"
#include "routing/route_table.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_status.h"
#include "ruvia/intrusive_list.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_scanner.h"
#include "transport/inbound_buffer.h"

namespace ruvia {
class http_io_buffer;
class http_response;
}  // namespace ruvia

// Lightweight per-stream and per-session state declarations shared by HTTP/2
// and HTTP/3 server sessions. Protocol-dependent CRTP I/O bases and dispatch
// templates live in multiplexed_session_dispatch.h.
namespace ruvia::detail {

class connection_context_services;
class context_services;
class http_response_tail;
class multiplexed_stream_signal;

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

// Four reads per connection. Waiting streams hold neither a read buffer nor
// a pool task. A slot covers the read and the submission of the bytes read.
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

    explicit multiplexed_file_read_limiter(response_file_io io) :
        io_(std::move(io)) {}
    multiplexed_file_read_limiter(const multiplexed_file_read_limiter&) = delete;
    multiplexed_file_read_limiter& operator=(const multiplexed_file_read_limiter&) = delete;

    [[nodiscard]] task<std::optional<slot>> acquire(multiplexed_stream_signal& signal);
    [[nodiscard]] response_file_source source(const http_response& response, multiplexed_stream_signal& signal) const;
    [[nodiscard]] task<bool> open_file_body(response_file_source& source, bool send_body, multiplexed_stream_signal& signal);

private:
    // A stream reset or shutdown interrupts the wait even when other
    // flow-controlled streams hold all the slots.
    struct waiter final {
        multiplexed_file_read_limiter& owner_;
        multiplexed_stream_signal& signal_;
        intrusive_list_link<waiter> link_{};

        ~waiter();
    };

    void wake_next() noexcept;
    static constexpr std::size_t max_slots_ = 4;
    response_file_io io_;
    intrusive_list<waiter, &waiter::link_> waiters_;
    std::size_t active_{0};
};

// One worker-affine lifetime for all request handlers and their connection
// resources. The protocol driver joins tasks_ before any of these borrows end.
class multiplexed_session final {
public:
    multiplexed_session(const worker_ref& worker, const stop_token& stop, const route_table& routes, const http_server_options& options, connection_scanner::entry& scanner_entry, bool request_stream, inbound_buffer_account* inbound_buffers = nullptr);
    multiplexed_session(worker_ref&&, const stop_token&, const route_table&, const http_server_options&, connection_scanner::entry&, bool, inbound_buffer_account* = nullptr) = delete;

    template <typename adapter_type>
    [[nodiscard]] bool dispatch(adapter_type adapter, const connection_context_services& services) noexcept;

    [[nodiscard]] bool terminated() const noexcept {
        return static_cast<bool>(error_);
    }
    [[nodiscard]] std::error_code error() const noexcept {
        return error_;
    }
    [[nodiscard]] bool terminate(std::error_code error) noexcept;
    // Counts peer requests, not pushes. True when this head starts a drain.
    [[nodiscard]] bool note_request_head() noexcept;

    const route_table& routes_;
    const http_server_options& options_;
    connection_scanner::entry& scanner_entry_;
    const bool request_stream_;
    const http_request_admission_policy admission_policy_;

private:
    std::optional<inbound_buffer_account> fallback_inbound_buffers_;

public:
    inbound_buffer_account& inbound_buffers_;
    multiplexed_file_read_limiter file_reads_;
    task_group tasks_;
    std::size_t accepted_request_heads_{};
    std::size_t tunnel_streams_{};

private:
    std::error_code error_;
};

// The one asynchronous wake primitive of a dispatched multiplexed stream. Body
// readers and writers waiting for send window or output budget share it and
// always re-check their own readiness after a wake.
class multiplexed_stream_signal final {
public:
    // Stop tracking before the dispatch epilogue retires the stream.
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
    [[nodiscard]] multiplexed_file_read_limiter& file_reads() const noexcept {
        return session_.file_reads_;
    }
    void note_response_body_written(std::size_t bytes) noexcept {
        if (tracker_) {
            tracker_->written(bytes);
        }
        if (bytes != 0) {
            output_progress_ = true;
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

    // A batch or compressed write can submit many DATA slices. Only its
    // outermost guard starts the completion clock; progress between waits
    // renews only the per-wait inactivity clock.
    class output_operation_guard final {
    public:
        explicit output_operation_guard(multiplexed_stream_signal& signal) noexcept;
        ~output_operation_guard() noexcept;
        output_operation_guard(const output_operation_guard&) = delete;
        output_operation_guard& operator=(const output_operation_guard&) = delete;

    private:
        multiplexed_stream_signal* owner_{};
    };

    multiplexed_stream_signal(const worker_ref& worker_value, multiplexed_session& session);
    multiplexed_stream_signal(worker_ref&&, multiplexed_session&) = delete;

    void wake() noexcept;
    // The stream ended abnormally (peer reset, local reset): every wait ends.
    void stop() noexcept;

    [[nodiscard]] bool stopped() const noexcept {
        return stopped_ || terminated();
    }

    [[nodiscard]] const stop_token& combined_stop_token(const stop_token& base_token) noexcept;
    [[nodiscard]] static const stop_token* resolve_combined_stop_token(void* raw, const stop_token& base_token) noexcept;

    [[nodiscard]] bool terminated() const noexcept {
        return session_.terminated();
    }

    [[nodiscard]] std::error_code terminal_error() const noexcept {
        return session_.error();
    }

    [[nodiscard]] stop_token session_stop_token() const {
        return session_.tasks_.token();
    }

    // Spans one whole wait for peer window / acknowledgements to free output
    // capacity; the connection scanner times it with output_wait_expired().
    void set_waiting_output(bool waiting) noexcept;

    [[nodiscard]] bool waiting_output() const noexcept {
        return waiting_output_;
    }

    // True once per wait when no DATA progress has been observed for
    // `inactivity` or the whole operation has run for `completion`. The
    // first scan starts the wait clock; a standalone wait is its own operation.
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
    multiplexed_session& session_;
    response_send_tracker* tracker_{};
    stop_source stop_source_;
    std::optional<stop_token> combined_token_;
    bool stopped_{false};
    bool waiting_output_{false};
    bool output_wait_expired_{false};
    bool output_progress_{false};
#if defined(_WIN32) && defined(RUVIA_ENABLE_HTTP3)
    std::uint64_t observed_body_bytes_{};
#endif
    std::int64_t output_last_progress_ms_{};
    std::optional<std::int64_t> output_wait_observed_ms_;
    std::optional<std::int64_t> output_operation_started_ms_;
    stop_registration parent_stop_{};
};

enum class multiplexed_body_store_status : std::uint8_t {
    stored,
    discarded,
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

    // Adopt owned DATA into an empty queue. Credit transfers only after
    // storage and its budget reservation both succeeded.
    [[nodiscard]] multiplexed_body_store_status enqueue_bounded(http_stream_data_event& event, std::size_t backlog_limit);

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

    // The caller releases the previous view and wakes the writer if it
    // returned credit, before borrowing the next chunk.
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

// A stream is published only after its validated head has reached the stable
// address from which the resolved route and every request view borrow.
class multiplexed_request_stream_state {
public:
    multiplexed_request_stream_state(const multiplexed_request_stream_state&) = delete;
    multiplexed_request_stream_state& operator=(const multiplexed_request_stream_state&) = delete;

    [[nodiscard]] http_stream_id id() const noexcept {
        return head_.stream_id();
    }
    [[nodiscard]] const http_stream_request_head_event& head() const& noexcept RUVIA_LIFETIMEBOUND {
        return head_;
    }
    const http_stream_request_head_event& head() const&& = delete;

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

    // Protocol submission, not local transport completion. A reset never
    // undoes a submitted head or permits a second response on this stream.
    void mark_response_committed() noexcept {
        response_ = response_phase::committed;
    }
    void mark_response_ended() noexcept {
        response_ = response_phase::ended;
    }
    [[nodiscard]] bool response_committed() const noexcept {
        return response_ != response_phase::pending;
    }
    [[nodiscard]] bool response_ended() const noexcept {
        return response_ == response_phase::ended;
    }

    [[nodiscard]] const route_resolution& resolution() const& noexcept RUVIA_LIFETIMEBOUND {
        return resolution_;
    }
    const route_resolution& resolution() const&& = delete;
    [[nodiscard]] bool reject_unsafe_early_data() const noexcept {
        return reject_unsafe_early_data_;
    }

    [[nodiscard]] multiplexed_body_store_status store_data(http_stream_data_event& event);
    [[nodiscard]] bool receive_message_end(http_stream_message_end_event& event);
    void mark_request_ended() noexcept;
    [[nodiscard]] bool request_ended() const noexcept {
        return body_queue_.ended();
    }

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

    // Only a running task publishes a signal. Its epilogue erases the stream
    // before the frame-owned signal dies. A pre-handshake stream has neither.
    void bind_dispatch(multiplexed_stream_signal& signal) noexcept {
        signal_ = &signal;
    }
    [[nodiscard]] multiplexed_stream_signal* signal() const noexcept {
        return signal_;
    }
    // Output capacity may have returned: a handler waiting for it retries.
    void wake_output_waiter() noexcept;

    [[nodiscard]] bool deadline_expired(std::int64_t now_ms) noexcept;
    void mark_tunnel() noexcept;

protected:
    multiplexed_request_stream_state(http_stream_request_head_event&& head, multiplexed_session& session) noexcept;
    ~multiplexed_request_stream_state();

    multiplexed_session& session_;

private:
    enum class response_phase : std::uint8_t {
        pending,
        committed,
        ended,
    };

    http_stream_request_head_event head_;
    http_request_trailers trailers_;
    std::optional<http_priority> priority_{};
    route_resolution resolution_{};
    multiplexed_request_body_queue body_queue_;
    std::size_t remaining_body_bytes_{0};
    multiplexed_stream_signal* signal_{};
    std::optional<http_request_body_failure> body_failure_{};
    multiplexed_request_body_deadline request_body_deadline_;
    bool reject_unsafe_early_data_{false};
    bool accepts_tunnel_data_{false};
    bool tunnel_{false};
    response_phase response_{response_phase::pending};
    bool trailers_published_{false};
};

// False asks the protocol to cancel the stream. All other outcomes either
// retain the DATA and its credit or return the credit before waking the writer.
[[nodiscard]] bool receive_multiplexed_data(multiplexed_request_stream_state* stream, http_stream_data_event& event, function_ref<void() noexcept> wake_writer);

[[nodiscard]] bool finish_multiplexed_advertisement_submit(http_submit_status status, const char* invalid_message, function_ref<void() noexcept> notify);

[[nodiscard]] task<http_response> respond_http_request_body_failure(const route_table& routes, const http_request& request, http_request_body_failure failure, const context_services& services, http_response_tail& tail);

}  // namespace ruvia::detail

#endif
