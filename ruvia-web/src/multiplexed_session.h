#pragma once

#include <algorithm>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <asio/cancellation_signal.hpp>

#include "connection_scanner.h"
#include "context_access.h"
#include "http_exchange_dispatch.h"
#include "http_request_admission.h"
#include "inbound_buffer_ops.h"
#include "inline_storage.h"
#include "response_coding_policy.h"
#include "response_file.h"
#include "response_stream_state.h"
#include "route_stream_dispatch.h"
#include "route_table.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/context.h"
#include "ruvia/event_loop.h"
#include "ruvia/failure_report.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/http_multiplexed_stream.h"
#include "ruvia/http_priority.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/http_server.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/worker_ref.h"
#include "server_options.h"
#include "server_socket_stream.h"
#include "transport_stream_end.h"

// Server stream machinery shared by HTTP/2 and HTTP/3 sessions: per-stream
// deadlines and wake-ups, session termination and drain, the per-stream
// request state with its body queue and the DATA chunk store policy, the
// bounded file reader, the CRTP bases for response sinks, request body readers
// and tunnel transports over one multiplexed stream, and the endpoint tails
// both dispatch spines end in.

namespace ruvia::detail {

// The session already owns and counts the dispatch task. Defer before
// materializing request views so peer events can advance without borrowing them.
class multiplexed_dispatch_turn final {
public:
    explicit multiplexed_dispatch_turn(const worker_ref& worker_value) :
        worker_(worker_value) {
        if (!worker_.valid()) {
            throw std::invalid_argument("multiplexed dispatch requires a worker");
        }
    }
    multiplexed_dispatch_turn(worker_ref&&) = delete;
    multiplexed_dispatch_turn(const worker_ref&&) = delete;
    multiplexed_dispatch_turn(const multiplexed_dispatch_turn&) = delete;
    multiplexed_dispatch_turn& operator=(const multiplexed_dispatch_turn&) = delete;
    multiplexed_dispatch_turn(multiplexed_dispatch_turn&&) = delete;
    multiplexed_dispatch_turn& operator=(multiplexed_dispatch_turn&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready() {
        if (std::exchange(started_, true)) {
            throw std::logic_error("multiplexed dispatch turn already awaited");
        }
        if (!worker_.is_current()) {
            throw std::logic_error("multiplexed dispatch requires its worker");
        }
        return false;
    }
    void await_suspend(std::coroutine_handle<> continuation) noexcept {
        worker_.defer_resume(continuation);
    }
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
[[nodiscard]] inline connection_scanner::phase multiplexed_inactivity_phase(multiplexed_inactivity_state state) noexcept {
    if (!state.peer_settings_received_ || state.header_block_in_progress_) {
        return connection_scanner::phase::reading_initial;
    }
    if (state.tunnel_active_) {
        return connection_scanner::phase::long_lived;
    }
    return state.stream_active_ ? connection_scanner::phase::idle : connection_scanner::phase::awaiting_stream;
}

class multiplexed_request_body_deadline final {
public:
    void open(std::int64_t now_ms) noexcept {
        open_ = true;
        opened_ms_ = now_ms;
        progress_ms_ = now_ms;
    }
    void progress(std::int64_t now_ms) noexcept {
        progress_ms_ = now_ms;
    }
    void close() noexcept {
        open_ = false;
    }
    [[nodiscard]] bool overdue(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) const noexcept {
        return open_ && ((inactivity.has_value() && now_ms - progress_ms_ >= ceil_milliseconds(inactivity->value()).count()) || (completion.has_value() && now_ms - opened_ms_ >= ceil_milliseconds(completion->value()).count()));
    }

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
    void request_timeout() noexcept {
        timeout_drain_ = true;
    }
    [[nodiscard]] bool needed(bool terminated, bool final_boundary) const noexcept {
        return !timer_.registered() && !terminated && (!final_boundary || timeout_drain_);
    }
    void mark_expired() noexcept {
        expired_ = timeout_drain_;
    }
    [[nodiscard]] bool expired() const noexcept {
        return expired_;
    }
    void cancel() noexcept {
        timer_.cancel();
    }

    template <typename duration_type, typename expired_type, typename failure_type>
    void arm(const worker_ref& worker_value, duration_type bound, expired_type on_expired, failure_type on_failure) noexcept {
        try {
            const bool scheduled = timer_.schedule(worker_value, deadline_after(bound), [on_expired](worker_timer_status outcome) noexcept {
                // Cancellation belongs to worker shutdown, which closes the session.
                if (outcome == worker_timer_status::expired) {
                    on_expired();
                }
            });
            if (!scheduled) {
                on_expired();
            }
        } catch (...) {
            on_failure();
        }
    }

    template <typename begin_type, typename finish_type>
    void request_timeout_drain(begin_type&& begin_drain, finish_type&& finish_if_ready) noexcept {
        request_timeout();
        begin_drain();
        finish_if_ready();
    }

    template <typename duration_type, typename expired_type, typename failure_type>
    void arm_if_needed(const worker_ref& worker_value, bool terminated, bool final_boundary, duration_type bound, expired_type&& on_expired, failure_type&& on_failure) noexcept {
        if (!needed(terminated, final_boundary)) {
            return;
        }
        arm(worker_value, bound, std::forward<expired_type>(on_expired), std::forward<failure_type>(on_failure));
    }

    // Handles expiry of the drain round-trip timer: finishes the protocol
    // GOAWAY boundary, wakes the writer, marks timeout expiry, and checks
    // whether the connection can now conclude its drain. `finish_protocol`
    // returns false when it already terminated the session.
    template <typename finish_protocol_type, typename wake_type, typename finish_ready_type>
    void finish_expired_drain(bool open, bool terminated, finish_protocol_type&& finish_protocol, wake_type&& wake_writer, finish_ready_type&& finish_if_ready) noexcept {
        if (!open || terminated) {
            return;
        }
        if (!finish_protocol()) {
            return;
        }
        mark_expired();
        wake_writer();
        finish_if_ready();
    }

    template <typename clean_finish_type, typename timeout_finish_type>
    void finish_if_ready(bool ready_to_finish, bool all_drained, clean_finish_type&& on_clean_finish, timeout_finish_type&& on_timeout_finish) noexcept {
        if (!ready_to_finish) {
            return;
        }
        if (all_drained) {
            on_clean_finish();
        } else if (expired()) {
            on_timeout_finish();
        }
    }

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

    [[nodiscard]] bool terminate(std::error_code error) noexcept {
        if (terminated()) {
            return false;
        }
        error_ = error ? error : std::make_error_code(std::errc::connection_aborted);
        if (stop_source_) {
            stop_source_->request_stop();
        }
        return true;
    }

    // Allocated on first use; already stopped once the session terminated.
    [[nodiscard]] stop_token token() {
        if (!stop_source_) {
            stop_source_.emplace();
            if (terminated()) {
                stop_source_->request_stop();
            }
        }
        return stop_source_->token();
    }

private:
    std::error_code error_;
    std::optional<stop_source> stop_source_;
};

// The one asynchronous wake primitive of a dispatched multiplexed stream. Body
// readers and writers waiting for send window or output budget share it and
// always re-check their own readiness after a wake.
class multiplexed_stream_signal final {
public:
    class output_wait_guard final {
    public:
        explicit output_wait_guard(multiplexed_stream_signal& signal) noexcept :
            signal_(signal) {
            signal_.set_waiting_output(true);
        }
        ~output_wait_guard() noexcept {
            signal_.set_waiting_output(false);
        }
        output_wait_guard(const output_wait_guard&) = delete;
        output_wait_guard& operator=(const output_wait_guard&) = delete;

    private:
        multiplexed_stream_signal& signal_;
    };

    // Spans one write operation (one DATA or datagram submission call) across
    // all of its output waits: write_completion_timeout_ bounds the call from
    // its start, and progress between waits renews only the per-wait
    // write_timeout_ clock. Operations do not nest.
    class output_operation_guard final {
    public:
        explicit output_operation_guard(multiplexed_stream_signal& signal) noexcept :
            signal_(signal) {
            signal_.output_operation_started_ms_ = steady_stamp_ms();
        }
        ~output_operation_guard() noexcept {
            signal_.output_operation_started_ms_.reset();
        }
        output_operation_guard(const output_operation_guard&) = delete;
        output_operation_guard& operator=(const output_operation_guard&) = delete;

    private:
        multiplexed_stream_signal& signal_;
    };

    multiplexed_stream_signal(const worker_ref& worker_value, multiplexed_session_termination& termination) :
        signal_(worker_value),
        termination_(termination) {}
    multiplexed_stream_signal(worker_ref&&, multiplexed_session_termination&) = delete;

    void wake() noexcept {
        signal_.notify();
    }

    // The stream ended abnormally (peer reset, local reset): every wait ends.
    void stop() noexcept {
        stopped_ = true;
        if (stop_source_) {
            stop_source_->request_stop();
        }
        wake();
    }

    [[nodiscard]] bool stopped() const noexcept {
        return stopped_ || termination_.terminated();
    }

    [[nodiscard]] const stop_token& combined_stop_token(const stop_token& base_token) noexcept {
        if (!combined_token_) {
            try {
                if (!stop_source_) {
                    stop_source_.emplace();
                }
                if (stopped()) {
                    stop_source_->request_stop();
                }
                if (base_token.stoppable()) {
                    auto* const source = &*stop_source_;
                    base_token.register_callback(parent_stop_, [source]() noexcept {
                        source->request_stop();
                    });
                }
                combined_token_.emplace(stop_source_->token());
            } catch (...) {
                ruvia::report_unhandled_failure("multiplexed stream stop token", std::current_exception());
                return base_token;
            }
        }
        return *combined_token_;
    }

    [[nodiscard]] static const stop_token* resolve_combined_stop_token(void* raw, const stop_token& base_token) noexcept {
        return &static_cast<multiplexed_stream_signal*>(raw)->combined_stop_token(base_token);
    }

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
    void set_waiting_output(bool waiting) noexcept {
        waiting_output_ = waiting;
        output_wait_observed_ms_.reset();
        output_wait_expired_ = false;
    }

    [[nodiscard]] bool waiting_output() const noexcept {
        return waiting_output_;
    }

    // True once per wait, in the scanner's clock, when the wait has been
    // observed for `inactivity` (write_timeout_) or its operation has run for
    // `completion` (write_completion_timeout_). The first observation starts
    // the wait clock; a wait outside any operation is its own operation.
    [[nodiscard]] bool output_wait_expired(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) noexcept {
        if (!waiting_output_ || output_wait_expired_) {
            return false;
        }
        if (!output_wait_observed_ms_.has_value()) {
            output_wait_observed_ms_ = now_ms;
        }
        const auto operation_started_ms = output_operation_started_ms_.value_or(*output_wait_observed_ms_);
        output_wait_expired_ = (inactivity.has_value() && now_ms - *output_wait_observed_ms_ >= ceil_milliseconds(inactivity->value()).count()) || (completion.has_value() && now_ms - operation_started_ms >= ceil_milliseconds(completion->value()).count());
        return output_wait_expired_;
    }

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
    explicit multiplexed_request_body_queue(inbound_buffer_account* inbound = nullptr) noexcept :
        queued_(inbound),
        active_(inbound) {}

    // Never too_large: the total limit belongs to the stream. Credit moves in
    // only after the append succeeded; otherwise it stays with the caller,
    // whose token returns it.
    [[nodiscard]] multiplexed_body_store_status enqueue_bounded(std::string_view bytes, http_received_data_credit&& credit, std::size_t backlog_limit) {
        const auto current_bytes = queued_.size();
        if (current_bytes > backlog_limit || bytes.size() > backlog_limit - current_bytes) {
            return multiplexed_body_store_status::backlog_overflow;
        }
        if (bytes.empty()) {
            queued_.merge_credit(std::move(credit));
            return multiplexed_body_store_status::stored;
        }
        try {
            queued_.append(bytes);
        } catch (const inbound_buffer_limit_error&) {
            return multiplexed_body_store_status::buffer_limit;
        }
        queued_.merge_credit(std::move(credit));
        return multiplexed_body_store_status::stored;
    }

    // Adopts an already-owned byte vector without copying when the queue is
    // empty and its heap capacity fits the inbound buffer budget.
    [[nodiscard]] multiplexed_body_store_status enqueue_bounded(std::vector<std::byte>&& owned_bytes, http_received_data_credit&& credit, std::size_t backlog_limit) {
        if (!queued_.empty()) {
            return enqueue_bounded(as_chars(byte_view(owned_bytes)), std::move(credit), backlog_limit);
        }
        if (owned_bytes.size() > backlog_limit) {
            return multiplexed_body_store_status::backlog_overflow;
        }
        if (owned_bytes.empty()) {
            queued_.merge_credit(std::move(credit));
            return multiplexed_body_store_status::stored;
        }
        queued_.discard_bytes();
        try {
            queued_.reservation_.resize_to(owned_bytes.capacity());
        } catch (const inbound_buffer_limit_error&) {
            return multiplexed_body_store_status::buffer_limit;
        }
        queued_.storage_.emplace<std::vector<std::byte>>(std::move(owned_bytes));
        queued_.merge_credit(std::move(credit));
        return multiplexed_body_store_status::stored;
    }

    // The consumer finished with the active view: its storage (beyond a small
    // retained capacity) and its credit return. True when credit returned, so
    // the caller can let the writer send it.
    bool release_active() noexcept {
        active_.clear_retaining_small();
        const bool returned = active_.credit_.has_value();
        active_.credit_.reset();
        return returned;
    }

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
    [[nodiscard]] std::string_view pop() & {
        (void)release_active();
        if (queued_.empty()) {
            return {};
        }
        active_.storage_.swap(queued_.storage_);
        active_.reservation_.swap(queued_.reservation_);
        if (queued_.credit_.has_value()) {
            active_.credit_.emplace(std::move(*queued_.credit_));
            queued_.credit_.reset();
        }
        queued_.clear_retaining_small();
        return active_.view();
    }
    std::string_view pop() && = delete;

    // Unlike pop(), copying into a tunnel's read window does not publish a
    // view. Keep the bytes and their receive credit queued until it succeeds.
    template <typename wake_writer_type>
    [[nodiscard]] bool append_queued(http_io_buffer& buffer, inbound_buffer_reservation* reservation, wake_writer_type wake_writer) {
        if (queued_.empty()) {
            return false;
        }
        const auto bytes = queued_.view();
        if (reservation != nullptr) {
            inbound_append_retiring(buffer, *reservation, bytes, queued_.reservation_, [this](bool reclaim_source) noexcept {
                if (reclaim_source) {
                    queued_.discard_bytes();
                } else {
                    queued_.clear_retaining_small();
                }
            });
        } else {
            buffer.append(bytes);
            queued_.clear_retaining_small();
        }
        if (queued_.credit_) {
            queued_.credit_.reset();
            wake_writer();
        }
        return true;
    }

    [[nodiscard]] std::size_t queued_bytes() const noexcept {
        return queued_.size();
    }

    // Moves queued bytes into `target`/`reservation` (zero-copy swap when
    // `target` is empty on the same account and queued storage is a string;
    // retiring append otherwise) and returns both active and queued credit.
    template <typename wake_writer_type>
    [[nodiscard]] bool transfer_queued(std::string& target, inbound_buffer_reservation& reservation, wake_writer_type wake_writer) {
        if (release_active()) {
            wake_writer();
        }
        if (queued_.empty()) {
            return false;
        }
        if (auto* queued_text = std::get_if<std::string>(&queued_.storage_); queued_text != nullptr && target.empty() && reservation.account() == queued_.reservation_.account()) {
            target.swap(*queued_text);
            reservation.swap(queued_.reservation_);
            queued_.clear_retaining_small();
        } else {
            inbound_append_retiring(target, reservation, queued_.view(), queued_.reservation_, [this](bool reclaim_source) noexcept {
                if (reclaim_source) {
                    queued_.discard_bytes();
                } else {
                    queued_.clear_retaining_small();
                }
            });
        }
        if (queued_.credit_) {
            queued_.credit_.reset();
            wake_writer();
        }
        return true;
    }

    // Every queued byte as storage the consumer owns from here on; its credit
    // returns now.
    [[nodiscard]] std::string take_queued() {
        std::string taken;
        if (auto* text = std::get_if<std::string>(&queued_.storage_)) {
            taken.swap(*text);
        } else {
            taken.assign(queued_.view());
        }
        queued_.discard_bytes();
        queued_.credit_.reset();
        return taken;
    }

    // Drops the content no consumer has taken and returns every credit. The
    // active chunk stays: the reader's last view borrows it until its next
    // read starts (body_reader::read).
    void discard_unread() noexcept {
        queued_.discard_bytes();
        queued_.credit_.reset();
        active_.credit_.reset();
    }

    // No consumer is left.
    bool discard() noexcept {
        const bool returned = queued_.credit_.has_value() || active_.credit_.has_value();
        discard_unread();
        active_.discard_bytes();
        return returned;
    }

private:
    struct charged_chunk final {
        explicit charged_chunk(inbound_buffer_account* inbound = nullptr) noexcept :
            reservation_(inbound) {}

        [[nodiscard]] bool empty() const noexcept {
            return size() == 0;
        }

        [[nodiscard]] std::size_t size() const noexcept {
            if (const auto* text = std::get_if<std::string>(&storage_)) {
                return text->size();
            }
            return std::get<std::vector<std::byte>>(storage_).size();
        }

        [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
            if (const auto* text = std::get_if<std::string>(&storage_)) {
                return *text;
            }
            return as_chars(byte_view(std::get<std::vector<std::byte>>(storage_)));
        }
        std::string_view view() const&& = delete;

        void append(std::string_view bytes) {
            if (auto* text = std::get_if<std::string>(&storage_)) {
                inbound_append(*text, reservation_, bytes);
                return;
            }
            inbound_append_bytes(std::get<std::vector<std::byte>>(storage_), reservation_, as_bytes(bytes));
        }

        void merge_credit(http_received_data_credit&& incoming) {
            if (!incoming.valid()) {
                return;
            }
            if (credit_.has_value()) {
                credit_->merge(std::move(incoming));
            } else {
                credit_.emplace(std::move(incoming));
            }
        }

        void clear_retaining_small() noexcept {
            if (auto* text = std::get_if<std::string>(&storage_)) {
                inbound_clear_retaining_small(*text, reservation_);
                return;
            }
            auto& raw = std::get<std::vector<std::byte>>(storage_);
            raw.clear();
            if (raw.capacity() > http_retained_string_bytes) {
                storage_.emplace<std::string>();
                reservation_.clear();
            } else {
                reservation_.shrink_to(raw.capacity());
            }
        }

        void discard_bytes() noexcept {
            storage_.emplace<std::string>();
            reservation_.clear();
        }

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
    [[nodiscard]] const std::optional<http_priority>& priority() const& noexcept RUVIA_LIFETIMEBOUND {
        return priority_;
    }
    const std::optional<http_priority>& priority() const&& = delete;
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

    void mark_response_committed() noexcept {
        response_committed_ = true;
    }
    [[nodiscard]] bool response_committed() const noexcept {
        return response_committed_;
    }

    // Once per stream: false when its route was already selected.
    [[nodiscard]] bool select_route(route_resolution resolution) noexcept {
        if (route_selected_) {
            return false;
        }
        resolution_ = std::move(resolution);
        route_selected_ = true;
        return true;
    }
    [[nodiscard]] bool route_selected() const noexcept {
        return route_selected_;
    }
    [[nodiscard]] const route_resolution& resolution() const& noexcept RUVIA_LIFETIMEBOUND {
        return resolution_;
    }
    const route_resolution& resolution() const&& = delete;

    [[nodiscard]] bool allows_tunnel_data(bool request_stream) const noexcept {
        if (!route_selected_) {
            return false;
        }
        if (request_stream) {
            return true;
        }
        const auto* resolved = resolution_.resolved();
        return resolved != nullptr && (resolved->route().endpoint().tunnel() != nullptr || resolved->route().endpoint().websocket() != nullptr);
    }

    // Non-CONNECT heads dispatch immediately. Record a declared oversize
    // before dispatch; consuming queued DATA never replenishes this limit.
    void prepare_request_body(const http_stream_request_snapshot& head, const http_request_admission_policy& policy, std::int64_t now_ms) noexcept {
        remaining_body_bytes_ = http_request_body_limit(resolution_, policy).read_ceiling();
        if (head.declared_content_length_ && *head.declared_content_length_ > remaining_body_bytes_ && resolution_.resolved() != nullptr) {
            mark_body_failure(http_request_body_failure::too_large);
        }
        if (head.body_open_) {
            request_body_deadline_.open(now_ms);
        } else {
            body_queue_.mark_ended();
        }
    }

    // One DATA chunk of the request body. Every stream queues the bytes with
    // their receive-window credit until the reader takes them. Credit not moved
    // from stays with the caller, whose token returns it.
    [[nodiscard]] multiplexed_body_store_status store_body(std::string_view data, http_received_data_credit&& credit, std::size_t backlog_limit) {
        if (data.size() > remaining_body_bytes_) {
            return multiplexed_body_store_status::too_large;
        }
        if (const auto status = body_queue_.enqueue_bounded(data, std::move(credit), backlog_limit); status != multiplexed_body_store_status::stored) {
            return status;
        }
        remaining_body_bytes_ -= data.size();
        return multiplexed_body_store_status::stored;
    }

    [[nodiscard]] multiplexed_body_store_status store_body(std::vector<std::byte>&& owned_data, http_received_data_credit&& credit, std::size_t backlog_limit) {
        const auto byte_count = owned_data.size();
        if (byte_count > remaining_body_bytes_) {
            return multiplexed_body_store_status::too_large;
        }
        if (const auto status = body_queue_.enqueue_bounded(std::move(owned_data), std::move(credit), backlog_limit); status != multiplexed_body_store_status::stored) {
            return status;
        }
        remaining_body_bytes_ -= byte_count;
        return multiplexed_body_store_status::stored;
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
    void discard_unread_body() noexcept {
        body_queue_.discard_unread();
    }

    // No handler borrows the content any more (it finished, or never ran):
    // credit for content received but never read returns so a stopped reader
    // cannot strand connection-level credit. True when any credit returned.
    bool discard_body() noexcept {
        return body_queue_.discard();
    }

    // Null when the route is not selected yet or the stream was dispatched.
    [[nodiscard]] multiplexed_stream_signal* begin_dispatch(const worker_ref& worker_value, multiplexed_session_termination& termination) {
        if (!route_selected_ || signal_) {
            return nullptr;
        }
        signal_.emplace(worker_value, termination);
        return &*signal_;
    }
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
    void wake_output_waiter() noexcept {
        if (signal_.has_value() && signal_->waiting_output()) {
            signal_->wake();
        }
    }

    // `now_ms` is the time of the read that carried the DATA.
    void note_request_body_progress(std::int64_t now_ms) noexcept {
        request_body_deadline_.progress(now_ms);
    }
    void mark_request_body_closed() noexcept {
        request_body_deadline_.close();
    }
    // The request body is still open and went `inactivity` without DATA, or
    // `completion` since it opened (request_body_timeout_ and
    // body_completion_timeout_).
    [[nodiscard]] bool request_body_overdue(std::int64_t now_ms, const std::optional<timeout_duration>& inactivity, const std::optional<timeout_duration>& completion) const noexcept {
        return request_body_deadline_.overdue(now_ms, inactivity, completion);
    }

    // The session counts its tunnel streams as it marks them.
    void mark_tunnel() noexcept {
        tunnel_ = true;
    }
    [[nodiscard]] bool tunnel() const noexcept {
        return tunnel_;
    }

protected:
    explicit multiplexed_request_stream_state(inbound_buffer_account* inbound) noexcept :
        body_queue_(inbound) {}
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
[[nodiscard]] inline multiplexed_stream_deadline_expiry check_multiplexed_stream_deadlines(multiplexed_request_stream_state& stream, std::int64_t now_ms, const server_config& server) noexcept {
    if (stream.request_body_overdue(now_ms, server.request_body_timeout_, server.body_completion_timeout_)) {
        return multiplexed_stream_deadline_expiry::request_body;
    }
    if (auto* signal = stream.signal(); signal != nullptr && signal->output_wait_expired(now_ms, server.write_timeout_, server.write_completion_timeout_)) {
        return multiplexed_stream_deadline_expiry::output_wait;
    }
    return multiplexed_stream_deadline_expiry::none;
}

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
        slot(slot&& other) noexcept :
            owner_(std::exchange(other.owner_, nullptr)) {}
        ~slot() noexcept {
            if (owner_ != nullptr) {
                auto* const owner = std::exchange(owner_, nullptr);
                --owner->active_;
                owner->released_.notify();
            }
        }

        slot(const slot&) = delete;
        slot& operator=(const slot&) = delete;
        slot& operator=(slot&&) = delete;

    private:
        friend class multiplexed_file_read_limiter;

        explicit slot(multiplexed_file_read_limiter& owner) noexcept :
            owner_(&owner) {}

        multiplexed_file_read_limiter* owner_;
    };

    explicit multiplexed_file_read_limiter(const worker_ref& worker_value, std::size_t max_slots = multiplexed_file_read_slots) :
        released_(worker_value),
        max_slots_(max_slots) {}
    multiplexed_file_read_limiter(worker_ref&&, std::size_t = multiplexed_file_read_slots) = delete;
    multiplexed_file_read_limiter(const multiplexed_file_read_limiter&) = delete;
    multiplexed_file_read_limiter& operator=(const multiplexed_file_read_limiter&) = delete;

    // Admission and its return obligation travel as one move-only value.
    template <typename stream_ended_predicate>
    [[nodiscard]] task<std::optional<slot>> acquire(stream_ended_predicate stream_ended) {
        while (active_ >= max_slots_) {
            co_await released_.wait();
            if (stream_ended()) {
                co_return std::nullopt;
            }
        }
        ++active_;
        co_return std::optional<slot>(slot(*this));
    }

    template <typename stream_ended_predicate>
    [[nodiscard]] task<std::optional<multiplexed_buffered_response_write_result>> open_file_body(std::optional<response_file_source>& source, const http_response& response, const response_file_io& file_io, stream_ended_predicate stream_ended) {
        source.emplace(response, file_io);
        bool opened = false;
        {
            const auto held = co_await acquire(stream_ended);
            if (!held) {
                co_return multiplexed_buffered_response_write_result{};
            }
            auto first = source->open_first();
            const auto* ready = std::get_if<bool>(&first);
            opened = ready != nullptr ? *ready : co_await std::move(std::get<task<bool>>(first));
        }
        if (stream_ended()) {
            co_return multiplexed_buffered_response_write_result{};
        }
        if (!opened) {
            co_return multiplexed_buffered_response_write_result{.file_failure_ = *source->failure()};
        }
        co_return std::nullopt;
    }

private:
    worker_signal released_;
    std::size_t max_slots_;
    std::size_t active_{0};
};

// Shared state and lifecycle for HTTP/2 and HTTP/3 streaming response sinks.
// Derived sinks supply the protocol-specific head submission, encoded DATA
// write, terminal finish, and abort check.
template <typename derived_type, typename stream_type>
class multiplexed_response_stream_sink_base {
public:
    [[nodiscard]] bool committed() const noexcept {
        return state_.committed();
    }

    [[nodiscard]] const http_response_stream_commit_plan* commit_plan() const& noexcept RUVIA_LIFETIMEBOUND {
        return state_.commit_plan();
    }
    const http_response_stream_commit_plan* commit_plan() const&& = delete;

    [[nodiscard]] bool aborted() const noexcept {
        return state_.aborted() || (!state_.ended() && (derived().stream_aborted() || signal_.terminated()));
    }

    // Traffic routes the interrupt source of output operations; worker() exposes the loop.
    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return signal_.worker();
    }
    const worker_ref& worker() const&& = delete;

    // Routes the stop requests of the writer's output operations.
    [[nodiscard]] operation_interrupt_source& output_interrupts() & noexcept RUVIA_LIFETIMEBOUND {
        return output_interrupts_;
    }
    operation_interrupt_source& output_interrupts() && = delete;

    task<stream_commit_result> commit() {
        if (state_.committed()) {
            throw std::logic_error("response stream is already committed");
        }
        co_await commit_head(http_response_trailer_intent::none);
        co_return state_.ended() ? stream_commit_result::completed : stream_commit_result::body;
    }

    void bind_context(context* context_value) {
        state_.bind_context(context_value);
    }

    void release_context() noexcept {
        state_.release_context();
    }

    task<void> write(std::string_view chunk) {
        throw_if_terminated();
        throw_if_body_failed();
        state_.ensure_body_allowed();
        if (chunk.empty() || !compression_.active()) {
            return write_encoded(chunk);
        }
        return compression_.write(chunk, state_, [this](std::string_view encoded) {
            return write_encoded(encoded);
        });
    }

    task<void> write_encoded(std::string_view chunk) {
        if (chunk.empty()) {
            co_return;
        }
        try {
            derived().check_encoded_data_write(co_await derived().write_encoded_data(chunk));
        } catch (...) {
            state_.mark_aborted();
            throw;
        }
    }

    task<sleep_status> sleep(timeout_duration duration, stop_token stop_token_value) {
        state_.ensure_body_allowed();
        // Connection termination wakes the sleep through the combined token and
        // then fails it; the caller's own stop still reports stop_requested.
        const stop_group stop_owner{std::move(stop_token_value), signal_.termination().token()};
        const auto result = co_await sleep_for(signal_.worker(), duration, stop_owner.token());
        if (signal_.terminated()) {
            throw inbound_transport_error(signal_.terminal_error(), derived_type::sleep_terminated_error_message);
        }
        if (derived().stream_aborted()) {
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), derived_type::sleep_reset_error_message);
        }
        co_return result;
    }

    task<void> end(std::vector<http_header> trailers) {
        // An empty terminal call is idempotent once the content ended.
        if (state_.ended()) {
            if (!trailers.empty()) {
                throw std::logic_error("response stream is already ended");
            }
            co_return;
        }
        throw_if_terminated();
        throw_if_body_failed();

        const inline_http_header_views views(trailers);
        const auto trailer_section = validate_http_response_trailers(views.view());
        const auto trailer_intent = response_trailer_intent(trailer_section);
        if (!state_.committed()) {
            co_await commit_head(trailer_intent);
        }
        throw_if_body_failed();
        if (state_.ended()) {
            co_return;
        }
        if (!trailer_section.empty()) {
            state_.ensure_trailers_allowed();
        }
        if (compression_.active()) {
            co_await finish_streaming_response_compression(compression_, state_, [this](std::string_view encoded) {
                return write_encoded(encoded);
            });
        }
        try {
            if constexpr (std::is_void_v<decltype(derived().finish_stream_response(trailer_section))>) {
                derived().finish_stream_response(trailer_section);
            } else {
                co_await derived().finish_stream_response(trailer_section);
            }
        } catch (...) {
            state_.mark_aborted();
            throw;
        }
        state_.mark_ended();
    }

protected:
    multiplexed_response_stream_sink_base(stream_type& stream, multiplexed_stream_signal& signal, http_known_method request_method, worker_codecs& codecs, http_response_coding_selection response_coding, const compression_config* compression, const http_cors_policy* cors) noexcept :
        stream_(stream),
        signal_(signal),
        request_method_(request_method),
        cors_(cors),
        compression_(codecs, response_coding, compression) {}

    void throw_if_terminated() const {
        if (signal_.terminated()) {
            throw inbound_transport_error(signal_.terminal_error(), derived_type::terminated_error_message);
        }
    }

    void throw_if_body_failed() {
        if (const auto& body_failure = stream_.body_failure(); body_failure.has_value()) {
            if (state_.committed()) {
                state_.mark_aborted();
            }
            if (*body_failure == http_request_body_failure::buffer_limit) {
                throw inbound_buffer_limit_error{};
            }
            throw make_http_protocol_error(*body_failure);
        }
    }

    stream_type& stream_;
    multiplexed_stream_signal& signal_;
    response_stream_state state_;
    http_known_method request_method_{http_known_method::unknown};
    const http_cors_policy* cors_;
    http_streaming_response_compression compression_;
    operation_interrupt_source output_interrupts_;

private:
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }

    task<void> commit_head(http_response_trailer_intent trailer_intent) {
        throw_if_terminated();
        throw_if_body_failed();
        co_await commit_streaming_response_head(
            state_, compression_, cors_,
            [this] {
            throw_if_terminated();
            throw_if_body_failed();
        },
            [this, trailer_intent](http_response&& response) {
            const auto commit_body_plan = plan_http_response_body(request_method_, response.status());
            compression_.activate(commit_body_plan);
            const auto submitted_head = derived().submit_streaming_head(std::move(response), trailer_intent);
            stream_.mark_response_committed();
            return submitted_head;
        });
        derived().wake_writer();
    }
};

// Shared streaming request-body reader loop for HTTP/2 and HTTP/3 streams.
// Derived readers provide the protocol-specific reset check, credit-return hook,
// and chunk extraction (returning flow-control credit); end-of-body publishes
// the terminal trailer section immediately before reporting EOF.
template <typename derived_type>
class multiplexed_request_body_reader_base {
public:
    static task<std::string_view> read_all_body(void* target, std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation) {
        return static_cast<derived_type*>(target)->read_all(body, reservation, max_bytes, std::move(operation));
    }

    // An interrupted read leaves queued chunks and flow-control credit for the
    // next read.
    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read(operation_options operation = {}) {
        operation_interrupt interrupt(interrupts_, signal_.worker(), operation, &signal_, &wake_signal, "request body read");
        throw_if_body_failed();
        if (auto* continue_output = std::exchange(continue_output_, nullptr)) {
            if (!continue_output->try_send_continue_sync()) {
                co_await continue_output->send_continue();
            }
        }
        for (;;) {
            interrupt.throw_if_interrupted();
            throw_if_body_failed();
            if (signal_.terminated()) {
                throw inbound_transport_error(signal_.terminal_error(), derived_type::terminated_error_message);
            }
            if (signal_.stopped() || derived().stream_aborted()) {
                throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), derived_type::reset_error_message);
            }
            const auto chunk = derived().pop_chunk();
            if (!chunk.empty()) {
                co_return ::ruvia::as_bytes(chunk);
            }
            if (state_.body_queue().ended()) {
                state_.publish_trailers();
                co_return std::nullopt;
            }
            co_await signal_.wait();
        }
    }

    // Transfers queued chunks directly into `body`/`reservation` without
    // double-charging `inbound_buffer_account`. An interruption retains bytes
    // already moved into `body` and leaves remaining chunks queued.
    [[nodiscard]] task<std::string_view> read_all(std::string& body, inbound_buffer_reservation& reservation, std::size_t max_bytes, operation_options operation = {}) {
        operation_interrupt interrupt(interrupts_, signal_.worker(), operation, &signal_, &wake_signal, "request body read");
        throw_if_body_failed();
        if (body.size() > max_bytes) {
            throw make_http_protocol_error(http_request_body_failure::too_large);
        }
        if (auto* continue_output = std::exchange(continue_output_, nullptr)) {
            if (!continue_output->try_send_continue_sync()) {
                co_await continue_output->send_continue();
            }
        }
        auto& queue = state_.body_queue();
        for (;;) {
            interrupt.throw_if_interrupted();
            throw_if_body_failed();
            if (signal_.terminated()) {
                throw inbound_transport_error(signal_.terminal_error(), derived_type::terminated_error_message);
            }
            if (signal_.stopped() || derived().stream_aborted()) {
                throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), derived_type::reset_error_message);
            }
            const auto queued_bytes = queue.queued_bytes();
            if (queued_bytes != 0) {
                if (queued_bytes > max_bytes - body.size()) {
                    throw make_http_protocol_error(http_request_body_failure::too_large);
                }
                (void)queue.transfer_queued(body, reservation, [this]() noexcept {
                    derived().on_credit_returned();
                });
                continue;
            }
            if (queue.release_active()) {
                derived().on_credit_returned();
            }
            if (queue.ended()) {
                state_.publish_trailers();
                co_return std::string_view(body);
            }
            co_await signal_.wait();
        }
    }

protected:
    multiplexed_request_body_reader_base(multiplexed_request_stream_state& state, multiplexed_stream_signal& signal, http_interim_response_output* continue_output) noexcept :
        state_(state),
        signal_(signal),
        continue_output_(continue_output) {}

    multiplexed_request_stream_state& state_;
    multiplexed_stream_signal& signal_;
    http_interim_response_output* continue_output_;
    operation_interrupt_source interrupts_;

private:
    static void wake_signal(void* raw) noexcept {
        static_cast<multiplexed_stream_signal*>(raw)->wake();
    }
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }
    void throw_if_body_failed() const {
        if (const auto& failure = state_.body_failure(); failure.has_value()) {
            if (*failure == http_request_body_failure::buffer_limit) {
                throw inbound_buffer_limit_error{};
            }
            throw make_http_protocol_error(*failure);
        }
    }
};

// Shared duplex CONNECT tunnel read loop and WebSocket write disposition
// forwarding for HTTP/2 and HTTP/3 streams.
template <typename derived_type>
class multiplexed_tunnel_transport_base {
public:
    [[nodiscard]] task<bool> read_more(http_io_buffer& buffer) {
        return read_more(buffer, []() noexcept {}, asio::cancellation_slot{});
    }

    // A cancellation emitted on `slot` wakes the wait; `check` runs before
    // every wait and may throw to abandon it. Input that has not been
    // consumed stays queued for the next read_more().
    template <typename check_type>
    [[nodiscard]] task<bool> read_more(http_io_buffer& buffer, check_type check, asio::cancellation_slot slot, inbound_buffer_reservation* reservation = nullptr) {
        const wake_assignment assignment(signal_, slot);
        for (;;) {
            derived().require_live();
            // Return any prior view's credit before an append can throw or
            // the reader can wait for more input.
            if (body_queue_.release_active()) {
                derived().wake_writer();
            }
            if (body_queue_.append_queued(buffer, reservation, [this]() noexcept {
                derived().wake_writer();
            })) {
                co_return true;
            }
            if (derived().receive_ended()) {
                co_return false;
            }
            derived().require_live();
            check();
            co_await signal_.wait();
        }
    }

protected:
    multiplexed_tunnel_transport_base(multiplexed_stream_signal& signal, multiplexed_request_body_queue& body_queue) noexcept :
        signal_(signal),
        body_queue_(body_queue) {}

    // While assigned, a cancellation emitted on the slot wakes this stream's waits.
    class wake_assignment final {
    public:
        wake_assignment(multiplexed_stream_signal& signal, asio::cancellation_slot slot) :
            slot_(slot) {
            if (slot_.is_connected()) {
                slot_.assign([&signal](asio::cancellation_type) noexcept {
                    signal.wake();
                });
            }
        }
        ~wake_assignment() {
            if (slot_.is_connected()) {
                slot_.clear();
            }
        }
        wake_assignment(const wake_assignment&) = delete;
        wake_assignment& operator=(const wake_assignment&) = delete;

    private:
        asio::cancellation_slot slot_;
    };

    multiplexed_stream_signal& signal_;
    multiplexed_request_body_queue& body_queue_;

private:
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }
};

// `request_stream`: the connection's listener is a request stream one.
[[nodiscard]] inline route_resolution resolve_multiplexed_stream_route(const route_table& routes, bool request_stream, std::string_view method_token, std::string_view target_path, std::string_view authority, std::string_view protocol) noexcept {
    const auto method = classify_http_method(method_token);
    if (request_stream) {
        return resolve_request_stream_route(method == http_known_method::connect);
    }
    const auto path = target_path.substr(0, target_path.find('?'));
    const auto extended_protocol = http_canonical_extended_connect_protocol(protocol);
    return routes.resolve(route_request_view{method, method_token, path, authority, extended_protocol});
}

template <typename notify_type>
[[nodiscard]] inline bool finish_multiplexed_advertisement_submit(http_submit_status status, const char* invalid_message, notify_type&& notify) {
    switch (status) {
        case http_submit_status::accepted:
            std::forward<notify_type>(notify)();
            return true;
        case http_submit_status::invalid_message:
            throw std::invalid_argument(invalid_message);
        case http_submit_status::closed:
        case http_submit_status::invalid_state:
        case http_submit_status::peer_capability_unavailable:
        case http_submit_status::peer_settings_pending:
        case http_submit_status::backpressured:
        case http_submit_status::peer_stream_limit_reached:
        case http_submit_status::local_stream_capacity_reached:
            return false;
    }
    return false;
}

[[nodiscard]] inline task<http_response> respond_http_request_body_failure(const route_table& routes, const http_request& request, http_request_body_failure failure, const context_services& services, http_response_tail& tail) {
    tail.disable_response_coding();
    return respond_http_request_rejection(routes, request, http_request_rejection::error(make_http_protocol_error(failure)), services);
}

// Stores one DATA chunk of a request body that is still wanted and applies
// the outcome, alike for HTTP/2 and HTTP/3. A streamed backlog past its bound
// cancels the stream. Content past the body limit or the inbound buffer
// budget fails the body: the response reports it (413, or 503 for the
// budget), or the stream is cancelled once a response was committed. The
// host operations:
//   cancel_stream() noexcept: resets a stream that cannot report the failure;
//   wake_writer() noexcept: lets the writer send returned credit.
template <typename cancel_type, typename wake_writer_type>
void store_multiplexed_request_body_chunk(multiplexed_request_stream_state& stream, http_stream_data_event& event, std::size_t backlog_limit, cancel_type&& cancel_stream, wake_writer_type&& wake_writer) {
    auto status = multiplexed_body_store_status::stored;
    {
        // Credit the stream does not keep returns here, before the writer is
        // woken for it.
        if (stream.body_queue().queued_bytes() == 0 && event.owns_bytes()) {
            auto owned = std::move(event).take_bytes();
            auto credit = std::move(event).take_credit();
            status = stream.store_body(std::move(owned), std::move(credit), backlog_limit);
        } else {
            const auto bytes = event.text();
            auto credit = std::move(event).take_credit();
            status = stream.store_body(bytes, std::move(credit), backlog_limit);
        }
    }
    if (status != multiplexed_body_store_status::stored) {
        stream.discard_unread_body();
        if (status == multiplexed_body_store_status::backlog_overflow) {
            cancel_stream();
            return;
        }
        stream.mark_body_failure(status == multiplexed_body_store_status::buffer_limit ? http_request_body_failure::buffer_limit : http_request_body_failure::too_large);
        if (stream.response_committed()) {
            cancel_stream();
            return;
        }
        wake_writer();
    }
    // A deferred HTTP/3 request observes the queue and failure at dispatch.
    if (auto* signal = stream.signal()) {
        signal->wake();
    }
}

// Queues the bytes of an accepted tunnel for its reader, alike for HTTP/2 and
// HTTP/3. The tunnel has no response left to report a backlog or inbound
// budget overflow, so `cancel_stream() noexcept` resets the stream as
// cancelled rather than truncating the byte stream.
template <typename cancel_type>
void store_multiplexed_tunnel_bytes(multiplexed_request_stream_state& stream, http_stream_data_event& event, std::size_t backlog_limit, cancel_type&& cancel_stream) {
    auto status = multiplexed_body_store_status::stored;
    {
        if (stream.body_queue().queued_bytes() == 0 && event.owns_bytes()) {
            auto owned = std::move(event).take_bytes();
            auto credit = std::move(event).take_credit();
            status = stream.body_queue().enqueue_bounded(std::move(owned), std::move(credit), backlog_limit);
        } else {
            const auto bytes = event.text();
            auto credit = std::move(event).take_credit();
            status = stream.body_queue().enqueue_bounded(bytes, std::move(credit), backlog_limit);
        }
    }
    if (status != multiplexed_body_store_status::stored) {
        stream.discard_unread_body();
        cancel_stream();
    } else if (auto* signal = stream.signal()) {
        signal->wake();
    }
}

// Completes a multiplexed response-stream route result. Returns true when the
// stream already terminated (peer abort before commit or committed head), or
// false when `response` holds a buffered route/recovered response to finish.
template <typename reset_type>
[[nodiscard]] inline bool complete_multiplexed_response_stream_dispatch(response_stream_dispatch_result& result_value, bool request_body_failed, const http_server_options& options, std::string_view remote_address, http_response_tail& tail, http_response& response, bool& body_failure_handled, reset_type&& reset_stream) {
    if (result_value.aborted_before_commit() != nullptr) {
        return true;
    }
    if (const auto committed_status = result_value.committed_status()) {
        if (const auto* failed = result_value.failed_after_commit()) {
            reset_stream(request_body_failed);
            if (!request_body_failed) {
                options.connection_failure_.invoke(remote_address, failed->exception());
            }
        } else if (request_body_failed) {
            reset_stream(true);
        }
        tail.record_access(options.access_log_, *committed_status);
        return true;
    }
    if (auto* route_response = result_value.route_response()) {
        response = std::move(*route_response).take_response();
    } else if (auto* recovered = result_value.recovered_failure()) {
        body_failure_handled = request_body_failed;
        response = std::move(*recovered).take_response();
    } else {
        throw std::logic_error("response stream dispatch returned no terminal alternative");
    }
    return false;
}

struct multiplexed_sync_finish_state final {
    std::optional<http_response_preparation> first_{};
    std::optional<std::string_view> remaining_body_{};
    std::optional<http_status_code> committed_status_{};
};

template <typename writer_type, typename reset_type>
[[nodiscard]] bool try_finish_multiplexed_buffered_response_sync(http_stream_id stream_id, const std::optional<http_request_body_failure>& body_failure, http_response& response, const context_services& request_services, const http_server_options& options, http_response_tail& tail, writer_type& writer, reset_type& reset_stream, multiplexed_sync_finish_state& deferred) {
    if (body_failure.has_value() || response.file_body() || response.has_multipart_file_body()) {
        return false;
    }
    deferred.first_.emplace(tail.prepare(response, options, request_services.worker()));
    const auto* first_ready = deferred.first_->ready();
    if (first_ready == nullptr) {
        return false;
    }
    if (request_services.stop_token().stop_requested()) {
        reset_stream(true);
        return true;
    }
    if (!writer.try_write_prepared_sync(stream_id, response, first_ready->write_plan_, deferred.remaining_body_, deferred.committed_status_)) {
        return false;
    }
    if (deferred.committed_status_) {
        tail.record_access(options.access_log_, *deferred.committed_status_);
    }
    return true;
}

template <typename writer_type, typename reset_type>
[[nodiscard]] task<void> finish_multiplexed_buffered_response(http_stream_id stream_id, const std::optional<http_request_body_failure>& body_failure, bool body_failure_handled, http_response& response, const http_request& request, const route_table& routes, const context_services& request_services, const http_server_options& options, std::string_view remote_address, http_response_tail& tail, writer_type& writer, reset_type reset_stream, multiplexed_sync_finish_state deferred = {}) {
    if (deferred.remaining_body_.has_value()) {
        const auto written = co_await writer.finish_remaining_body(stream_id, *deferred.remaining_body_, *deferred.committed_status_);
        if (written.committed_status_) {
            tail.record_access(options.access_log_, *written.committed_status_);
        }
        co_return;
    }
    if (body_failure.has_value() && !body_failure_handled) {
        body_failure_handled = true;
        response = co_await respond_http_request_body_failure(routes, request, *body_failure, request_services, tail);
        deferred.first_.reset();
    }
    if (!deferred.first_.has_value()) {
        deferred.first_.emplace(tail.prepare(response, options, request_services.worker()));
    }
    const auto* first_ready = deferred.first_->ready();
    auto preparation = first_ready != nullptr ? *first_ready : co_await tail.finish_prepare(*deferred.first_, response, options, routes, request_services);
    if (body_failure.has_value() && !body_failure_handled) {
        response = co_await respond_http_request_body_failure(routes, request, *body_failure, request_services, tail);
        const auto after_body_failure = tail.prepare(response, options, request_services.worker());
        const auto* ready = after_body_failure.ready();
        preparation = ready != nullptr ? *ready : co_await tail.finish_prepare(after_body_failure, response, options, routes, request_services);
    }
    if (request_services.stop_token().stop_requested()) {
        reset_stream(true);
        co_return;
    }
    auto written = co_await writer.write(stream_id, response, preparation.write_plan_);
    if (written.file_failure_ && !written.committed_status_) {
        // Nothing of the response was sent: the stream gets the error
        // response instead of a reset.
        options.connection_failure_.invoke(remote_address, written.file_failure_->fault());
        tail.disable_response_coding();
        response = co_await tail.effective_routes(routes).respond_error(request, written.file_failure_->response_error(), tail.effective_services(request_services));
        const auto after_file_failure = tail.prepare(response, options, request_services.worker());
        const auto* ready = after_file_failure.ready();
        preparation = ready != nullptr ? *ready : co_await tail.finish_prepare(after_file_failure, response, options, routes, request_services);
        written = co_await writer.write(stream_id, response, preparation.write_plan_);
        if (written.file_failure_ && !written.committed_status_) {
            reset_stream(false);
        }
    }
    if (written.file_failure_) {
        options.connection_failure_.invoke(remote_address, written.file_failure_->fault());
    }
    if (written.committed_status_) {
        tail.record_access(options.access_log_, *written.committed_status_);
    }
}

// Runs a tunnel route over one multiplexed stream. A request stream
// listener's tunnel route may refuse through `refusal_sink`, the stream's
// ordinary response stream, instead of establishing the tunnel. Returns the
// buffered response still to finish; none when the stream is answered -- the
// tunnel ran, or the refusal was committed on the sink.
template <typename transport_type, typename sink_type, typename commit_upgrade_type, typename commit_websocket_type>
[[nodiscard]] task<std::optional<http_response>> execute_multiplexed_tunnel_endpoint(sink_type& refusal_sink, const route_table& routes, const http_request& request, const resolved_route& resolved, const context_services& dispatch_services, const http_server_options& options, connection_scanner::entry& scanner_entry, inbound_buffer_account& inbound, tunnel_request_kind kind, http_response_tail& tail, commit_upgrade_type commit_upgrade, commit_websocket_type commit_websocket) {
    auto refusal_writer = make_response_stream_writer(refusal_sink);
    auto upgrade_services = dispatch_services;
    if (is_request_stream_tunnel_route(resolved.route())) {
        upgrade_services.bind_response_stream(refusal_writer);
    }
    auto buffered = co_await execute_tunnel_upgrade_session<transport_type>(routes, request, resolved, upgrade_services, options, scanner_entry, inbound, kind, std::string_view{}, std::move(commit_upgrade), std::move(commit_websocket));
    if (refusal_sink.committed()) {
        tail.record_access(options.access_log_, committed_response_stream_status(refusal_sink));
        co_return std::nullopt;
    }
    co_return buffered;
}

// Committed head metadata returned by a multiplexed buffered-response adapter.
struct multiplexed_committed_head final {
    http_status_code status_{http_status::ok};
    bool send_body_{false};
};

// Shared file-body streaming loop for HTTP/2 and HTTP/3 buffered response
// writers. Reads each chunk only after protocol send capacity is available and
// a bounded file-read slot is held; releases the read buffer right after each
// chunk submission.
template <typename adapter_type>
[[nodiscard]] task<multiplexed_buffered_response_write_result> write_multiplexed_file_body(adapter_type adapter, multiplexed_file_read_limiter& file_reads, response_file_source& source, http_status_code committed_status) {
    adapter.on_file_body_start();
    for (;;) {
        std::optional<multiplexed_file_read_limiter::slot> slot;
        std::size_t max_bytes = response_file_read_ahead_bytes;
        if (source.file_bytes_pending()) {
            if (!(co_await adapter.await_send_capacity())) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            auto acquired = co_await file_reads.acquire([&adapter]() noexcept {
                return adapter.stream_ended();
            });
            if (!acquired) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            slot.emplace(std::move(*acquired));
            if (adapter.stream_ended()) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            const auto capacity = adapter.available_send_capacity();
            if (!capacity.has_value()) {
                co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
            }
            if (*capacity == 0) {
                continue;
            }
            max_bytes = *capacity;
        }
        const auto chunk = co_await source.next(max_bytes);
        if (chunk.kind() == response_body_chunk::kind_type::failed) {
            adapter.reset_internal_error();
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status, .file_failure_ = *source.failure()};
        }
        if (chunk.kind() == response_body_chunk::kind_type::end) {
            if constexpr (std::is_void_v<decltype(adapter.finish_file_body())>) {
                adapter.finish_file_body();
            } else {
                co_await adapter.finish_file_body();
            }
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
        }
        if (adapter.stream_aborted_before_chunk()) {
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
        }
        const auto status = co_await adapter.write_file_chunk(chunk.bytes());
        const bool ok = adapter.file_chunk_written(status);
        source.release_buffer();
        if (!ok) {
            co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
        }
    }
}

// Shared synchronous fast path for HTTP/2 and HTTP/3 buffered response writers.
template <typename adapter_type>
[[nodiscard]] bool try_write_multiplexed_prepared_sync(adapter_type adapter, http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status) {
    if (adapter.stream_ended()) {
        return true;
    }
    if (!write_plan.body_plan().body_suppressed() && (response.file_body() || response.has_multipart_file_body())) {
        return false;
    }
    const auto head_commit = adapter.submit_head(response, std::move(write_plan));
    if (!head_commit) {
        return true;
    }
    committed_status = head_commit->status_;
    if (!head_commit->send_body_) {
        adapter.on_bodyless_committed();
        return true;
    }
    return adapter.try_write_memory_body_sync(response, remaining_body);
}

// Shared asynchronous buffered/file response writer for HTTP/2 and HTTP/3.
template <typename adapter_type>
[[nodiscard]] task<multiplexed_buffered_response_write_result> write_multiplexed_buffered_response(adapter_type adapter, multiplexed_file_read_limiter& file_reads, const response_file_io& file_io, http_response& response, http_buffered_response_write_plan write_plan) {
    if (adapter.stream_ended()) {
        co_return multiplexed_buffered_response_write_result{};
    }
    std::optional<response_file_source> source;
    if (!write_plan.body_plan().body_suppressed() && (response.file_body() || response.has_multipart_file_body())) {
        if (const auto open_failure = co_await file_reads.open_file_body(source, response, file_io, [&adapter]() noexcept {
            return adapter.stream_ended();
        })) {
            co_return *open_failure;
        }
    }
    const auto head_commit = adapter.submit_head(response, std::move(write_plan));
    if (!head_commit) {
        co_return multiplexed_buffered_response_write_result{};
    }
    const auto committed_status = head_commit->status_;
    if (!head_commit->send_body_) {
        adapter.on_bodyless_committed();
        co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
    }
    if (source) {
        co_return co_await write_multiplexed_file_body(std::move(adapter), file_reads, *source, committed_status);
    }
    co_await adapter.write_memory_body(response);
    co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
}

// Shared request-stream dispatch spine for HTTP/2 and HTTP/3 after the
// protocol-specific request head and channels have been assembled:
//   admit -> bind body reader / combined stop -> early/body-failure check ->
//   endpoint switch (rejection / tunnel / websocket / response_stream /
//   buffered) -> sync/async buffered response finish.
template <typename adapter_type>
[[nodiscard]] task<void> dispatch_multiplexed_request_stream(adapter_type adapter, multiplexed_request_stream_state& stream, multiplexed_stream_signal& signal, const http_request& request, http_server_expectation_plan expectation_plan, std::chrono::steady_clock::time_point request_start, bool connect_pending, const http_request_admission_policy& admission_policy, const context_services& admission_services, http_interim_response_output& interim_output, const route_table& routes, const http_server_options& options, connection_scanner::entry& scanner_entry, inbound_buffer_account& inbound_buffers, std::string_view remote_address) {
    using body_reader_type = typename adapter_type::body_reader_type;
    using response_sink_type = typename adapter_type::response_sink_type;
    using tunnel_transport_type = typename adapter_type::tunnel_transport_type;

    const auto& resolution = stream.resolution();
    http_response_tail tail(request, request_start);
    auto request_services = admission_services;
    tail.bind_services(request_services);
    const auto admission = tail.admit(
        {
            .resolution_ = resolution,
            .expectation_ = &expectation_plan,
            .reject_unsafe_early_data_ = adapter.reject_replay_unsafe_early_request(),
        },
        admission_policy, request_services);
    const auto* resolved = admission.resolved();

    std::optional<body_reader_binding<body_reader_type>> body_reader_storage;
    if (!connect_pending && !stream.body_failure().has_value()) {
        const bool continue_on_read = expectation_plan == http_server_expectation_plan::send_continue && resolved != nullptr;
        adapter.emplace_body_reader(body_reader_storage, continue_on_read ? &interim_output : nullptr);
    }
    auto dispatch_services = request_services;
    if (body_reader_storage) {
        dispatch_services.bind_request_body(body_reader_storage->facade(), &body_reader_storage->reader(), &body_reader_type::read_all_body);
    }
    dispatch_services.bind_lazy_stop_token(&signal, &multiplexed_stream_signal::resolve_combined_stop_token);

    const auto reset_dispatch_stream = [&adapter](bool cancelled) noexcept {
        adapter.reset_stream(cancelled);
    };
    http_response response;
    bool body_failure_handled = false;
    if (const auto& body_failure = stream.body_failure(); body_failure.has_value() && admission.endpoint() != http_request_endpoint::rejection && admission.endpoint() != http_request_endpoint::too_early) {
        body_failure_handled = true;
        response = co_await respond_http_request_body_failure(routes, request, *body_failure, request_services, tail);
    } else {
        switch (admission.endpoint()) {
            case http_request_endpoint::rejection:
                tail.disable_response_coding();
                response = co_await respond_http_request_rejection(routes, request, *admission.rejection(), request_services);
                break;
            case http_request_endpoint::too_early:
                tail.disable_response_coding();
                // Replay rejection bypasses application and error handlers alike.
                response.status(http_status::too_early);
                response.static_body(static_text{"Replay-unsafe request requires a completed handshake"});
                body_failure_handled = true;
                break;
            case http_request_endpoint::tunnel: {
                if (!adapter.can_accept_tunnel()) {
                    adapter.reset_stream(false);
                    co_return;
                }
                auto commit = [&adapter, &tail](context& context_value, const http_response& head_response) {
                    adapter.submit_connect_head(head_response);
                    return adapter.finish_upgrade_commit(head_response.status(), context_value, tail);
                };
                auto commit_websocket = [&adapter, &request, &tail](context& context_value, const websocket_route_endpoint& endpoint, std::span<const http_header_view> headers) -> websocket_upgrade_attempt<tunnel_transport_type> {
                    const auto validation = adapter.validate_websocket(request, endpoint.handshake_validation());
                    if (!validation) {
                        return tl::unexpected(reject_request_stream_websocket(context_value, validation.error()));
                    }
                    const auto handshake = adapter.submit_websocket(request, validation, {.supported_subprotocols_ = endpoint.subprotocols(), .response_headers_ = headers, .deflate_ = endpoint.deflate()});
                    return websocket_upgrade_commit<tunnel_transport_type>(adapter.finish_upgrade_commit(http_status::ok, context_value, tail), handshake.compression(), handshake.subprotocol());
                };
                std::optional<response_sink_type> refusal_sink;
                adapter.emplace_response_sink(refusal_sink, request.known_method(), *options.codecs_, *tail.coding_policy().selection(), options.compression_ ? &*options.compression_ : nullptr, tail.cors(options));
                auto buffered = co_await execute_multiplexed_tunnel_endpoint<tunnel_transport_type>(*refusal_sink, routes, request, *resolved, dispatch_services, options, scanner_entry, inbound_buffers, admission.tunnel_kind(), tail, commit, commit_websocket);
                if (!buffered) {
                    co_return;
                }
                response = std::move(*buffered);
                break;
            }
            case http_request_endpoint::websocket: {
                const auto& endpoint = *resolved->route().endpoint().websocket();
                const auto validation = adapter.validate_websocket(request, endpoint.handshake_validation());
                if (!validation) {
                    response = co_await respond_websocket_handshake_failure(routes, request, validation.error(), request_services, tail);
                    break;
                }
                if (!adapter.can_accept_websocket()) {
                    adapter.reset_stream(false);
                    co_return;
                }
                auto commit = [&adapter, &request, &validation, &endpoint, &tail](context& context_value, std::span<const http_header_view> headers) {
                    const auto handshake = adapter.submit_websocket(request, validation, {.supported_subprotocols_ = endpoint.subprotocols(), .response_headers_ = headers, .deflate_ = endpoint.deflate()});
                    return websocket_upgrade_commit<tunnel_transport_type>(adapter.finish_upgrade_commit(http_status::ok, context_value, tail), handshake.compression(), handshake.subprotocol());
                };
                auto buffered = co_await execute_websocket_upgrade_session<tunnel_transport_type>(routes, request, *resolved, dispatch_services, options, scanner_entry, inbound_buffers, std::string_view{}, commit);
                if (!buffered) {
                    co_return;
                }
                response = std::move(*buffered);
                break;
            }
            case http_request_endpoint::response_stream: {
                adapter.prepare_response_stream_dispatch();
                std::optional<response_sink_type> sink_value;
                adapter.emplace_response_sink(sink_value, request.known_method(), *options.codecs_, *tail.coding_policy().selection(), options.compression_ ? &*options.compression_ : nullptr, tail.cors(options));
                auto result_value = co_await dispatch_response_stream_with(*sink_value, routes, request, *resolved, dispatch_services, [&adapter]() noexcept {
                    return adapter.stream_aborted();
                });
                if (complete_multiplexed_response_stream_dispatch(result_value, stream.body_failure().has_value(), options, remote_address, tail, response, body_failure_handled, reset_dispatch_stream)) {
                    co_return;
                }
                break;
            }
            case http_request_endpoint::buffered:
                if (resolved == nullptr) {
                    co_await routes.dispatch_buffered_response(request, resolution, options.document_root_.binding(), dispatch_services, admission.static_file_mode(), response);
                    break;
                }
                body_failure_handled = co_await routes.dispatch_resolved_route(request, *resolved, dispatch_services, &stream.body_failure(), response);
                break;
        }
    }

    multiplexed_sync_finish_state sync_finish;
    if (!try_finish_multiplexed_buffered_response_sync(adapter.stream_id(), stream.body_failure(), response, request_services, options, tail, adapter.writer(), reset_dispatch_stream, sync_finish)) {
        co_await finish_multiplexed_buffered_response(adapter.stream_id(), stream.body_failure(), body_failure_handled, response, request, routes, request_services, options, remote_address, tail, adapter.writer(), reset_dispatch_stream, std::move(sync_finish));
    }
}

}  // namespace ruvia::detail
