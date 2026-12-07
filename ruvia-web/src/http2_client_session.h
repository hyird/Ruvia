#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ruvia/client_tcp_transport.h"
#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"

#ifdef RUVIA_ENABLE_HTTP2
#include "ruvia/http2_connection.h"
#include "ruvia/http2_frame.h"
#endif

namespace ruvia::detail {

#ifdef RUVIA_ENABLE_HTTP2
enum class http2_client_session_start_status : std::uint8_t {
    started,
    // transport_ names the failure, including EOF before the peer SETTINGS.
    transport_failed,
    protocol_failed,
};

struct http2_client_session_start_result final {
    http2_client_session_start_status status_{http2_client_session_start_status::started};
    client_transport_result transport_{};
};

enum class http2_client_data_status : std::uint8_t {
    // Every byte was submitted and its output reached the transport, or the
    // session ended meanwhile; the caller judges that end itself.
    submitted,
    // The caller's stop condition held, or the session ended, before every
    // byte was submitted.
    stopped,
    // The core refused the DATA: the stream no longer sends, or the input
    // contradicts its declared length or state (std::logic_error).
    rejected,
};

class http_client_connection;

// The HTTP/2 client connection driver: preface, the sole socket reader and
// writer, event drain, DATA submission under flow control, PING liveness and
// generation-safe failure over a borrowed client_tcp_transport. The writer
// transfers complete frame-bounded batches into its own storage, so a feed()
// or submit during an in-flight write never invalidates the bytes being
// written. Worker-affine and address-stable; the owner joins `tasks` before
// retiring it.
class http2_client_session final {
public:
    // `ping_interval` bounds silence: no received frame for one interval sends
    // a PING, and another silent interval fails the session with timeout.
    http2_client_session(http_client_connection& handler, client_tcp_transport& transport, task_scope& tasks, const worker_ref& worker_value, std::optional<timeout_duration> ping_interval);
    http2_client_session(http_client_connection&, client_tcp_transport&, task_scope&, worker_ref&&, std::optional<timeout_duration>) = delete;

    http2_client_session(const http2_client_session&) = delete;
    http2_client_session& operator=(const http2_client_session&) = delete;

    // Starts a new generation over the freshly connected transport: flushes the
    // client preface, reads until the peer SETTINGS (draining events through
    // the handler), then spawns the reader and writer. The previous
    // generation's tasks must have finished.
    [[nodiscard]] task<http2_client_session_start_result> start(http2_connection_options options, const operation_deadline& timeout);

    // The live connection of the current generation; check usable() first.
    [[nodiscard]] ::ruvia::http2_connection& connection() noexcept;
    [[nodiscard]] bool has_connection() const noexcept;
    // Accepts new streams: started, not failed and not draining.
    [[nodiscard]] bool usable() const noexcept;
    [[nodiscard]] std::size_t available_request_streams(std::size_t local_limit) const noexcept;

    // Reader or writer of some generation is still running.
    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] bool failed() const noexcept;
    [[nodiscard]] bool draining() const noexcept;
    [[nodiscard]] bool writing() const noexcept;
    // begin_close() queued its GOAWAY and the generation has not ended yet.
    [[nodiscard]] bool closing() const noexcept;
    [[nodiscard]] std::uint64_t generation() const noexcept;
    // Successful transport reads of the reader, across generations. A stream
    // compares it with its value when its head was submitted: no read since
    // means the session never proved alive while the stream waited.
    [[nodiscard]] std::uint64_t input_reads() const noexcept;
    // GOAWAY, an unprocessed request or exhausted stream IDs: no new streams.
    void mark_draining() noexcept;
    void wake_writer() noexcept;
    // Notified after every input batch, state transition and completed write.
    [[nodiscard]] worker_signal& state_signal() noexcept;
    // Notified only when the request-stream capacity grew (a stream closed or
    // the peer raised SETTINGS_MAX_CONCURRENT_STREAMS) or the session stopped
    // admitting streams, so a parked request submitter is not woken by
    // unrelated input. A submitter's own cancellation notifies it explicitly.
    [[nodiscard]] worker_signal& capacity_signal() noexcept;

    // Fails the current generation once: aborts the transport, reports the
    // failure to the handler and wakes every waiter.
    void fail(const client_transport_result& transport, std::exception_ptr failure = {}) noexcept;

    // The one client-initiated close of a running generation (RFC 9113
    // section 6.8: GOAWAY before closing). Stops admitting streams, queues
    // GOAWAY(NO_ERROR) and lets the writer fail the generation with `transport`
    // once every queued frame reached the transport, or after
    // one second. Streams still open are not cancelled
    // here; the bound ends them with the generation. Returns true while that
    // close is pending. Without a running generation that can send the frame
    // (or a timer to bound it) the generation fails at once and this returns
    // false.
    bool begin_close(const client_transport_result& transport) noexcept;

    // Requests a RST_STREAM (CANCEL unless the stream's input was malformed);
    // allocation failure fails the connection.
    void submit_reset(http_stream_id stream_id, http2_error_code error = http2_error_code::cancel) noexcept;

    // Submits `bytes` on `stream_id` in DATA frames of at most `chunk_bytes`,
    // waiting for each batch to reach the transport and for send window.
    // An empty input ending the stream is still one DATA frame, sent only
    // while both send windows are positive (RFC 9113 section 6.9).
    // `stop()` is checked before each submission and after each wait. Input
    // beyond the declared Content-Length is rejected (invalid_message), as is
    // a stream that no longer sends (std::logic_error); other exceptions
    // propagate.
    template <typename stop_type>
    [[nodiscard]] task<http2_client_data_status> send_data(http_stream_id stream_id, std::string_view bytes, http2_end_stream end_stream, std::size_t chunk_bytes, stop_type stop, bool* end_submitted = nullptr) {
        const auto generation = generation_;
        bool end_pending = http2_ends_stream(end_stream);
        while (!bytes.empty() || end_pending) {
            if (ended(generation) || stop()) {
                co_return http2_client_data_status::stopped;
            }
            if (connection_->stream_aborted(stream_id)) {
                co_return http2_client_data_status::rejected;
            }
            http_data_submit_result submitted{};
            try {
                submitted = connection_->submit_data(stream_id, bytes, end_stream, chunk_bytes);
            } catch (const std::logic_error&) {
                co_return http2_client_data_status::rejected;
            }
            bytes.remove_prefix(submitted.consumed_bytes_);
            if (submitted.status_ == http_data_submit_status::complete) {
                if (end_pending && end_submitted != nullptr) {
                    *end_submitted = true;
                }
                end_pending = false;
            }
            wake_writer();
            if (submitted.status_ == http_data_submit_status::closed || submitted.status_ == http_data_submit_status::invalid_message) {
                co_return http2_client_data_status::rejected;
            }
            if (submitted.status_ == http_data_submit_status::expectation_pending) {
                // 100 (Continue) and the continue timeout both wake state waiters.
                co_await state_signal_.wait();
                continue;
            }
            co_await wait_output_flushed(stop);
            if (submitted.status_ == http_data_submit_status::backpressured) {
                while (should_wait_for_send_window(generation, stream_id, stop)) {
                    co_await state_signal_.wait();
                }
            }
        }
        co_return http2_client_data_status::submitted;
    }

    // Ends a request stream with `trailers`, or without them with an empty
    // END_STREAM DATA frame, which waits for positive send windows like
    // send_data(). Rejected when the stream no longer sends (std::logic_error),
    // the content is incomplete or a trailer is invalid (invalid_message).
    template <typename stop_type>
    [[nodiscard]] task<http2_client_data_status> finish_request(http_stream_id stream_id, std::span<const http_header> trailers, stop_type stop) {
        const auto generation = generation_;
        for (;;) {
            if (ended(generation) || stop()) {
                co_return http2_client_data_status::stopped;
            }
            if (connection_->stream_aborted(stream_id)) {
                co_return http2_client_data_status::rejected;
            }
            http_finish_status finished{};
            try {
                finished = submit_request_finish(stream_id, trailers);
            } catch (const std::logic_error&) {
                co_return http2_client_data_status::rejected;
            }
            wake_writer();
            if (finished == http_finish_status::accepted) {
                co_await wait_output_flushed(stop);
                co_return http2_client_data_status::submitted;
            }
            if (finished != http_finish_status::backpressured) {
                co_return http2_client_data_status::rejected;
            }
            while (should_wait_for_send_window(generation, stream_id, stop)) {
                co_await state_signal_.wait();
            }
        }
    }

    [[nodiscard]] bool output_flushed() const noexcept;

    // Waits until every queued frame reached the transport, the session ended
    // or `stop()` holds.
    template <typename stop_type>
    [[nodiscard]] task<void> wait_output_flushed(stop_type stop) {
        const auto generation = generation_;
        while (!ended(generation) && (connection_->wants_write() || writing_) && !stop()) {
            co_await state_signal_.wait();
        }
    }

    // Drops the retired connection once no generation is running. Escaped
    // DATA credits stay valid; they only reference the memory resource.
    void reset() noexcept;

private:
    static constexpr std::size_t read_buffer_bytes = 16384;
    static constexpr std::size_t write_batch_bytes = 4 * http2_default_max_frame_size + 4096;

    [[nodiscard]] bool ended(std::uint64_t generation) const noexcept;
    [[nodiscard]] http_finish_status submit_request_finish(http_stream_id stream_id, std::span<const http_header> trailers);

    // WINDOW_UPDATE and SETTINGS can unblock a send without a stream event.
    template <typename stop_type>
    [[nodiscard]] bool should_wait_for_send_window(std::uint64_t generation, http_stream_id stream_id, stop_type& stop) const {
        if (ended(generation) || stop()) {
            return false;
        }
        const auto window = connection_->send_window_state(stream_id);
        return window && window->available_ == 0 && !connection_->stream_aborted(stream_id);
    }

    void schedule_ping(std::uint64_t generation, std::chrono::steady_clock::time_point deadline);

    // Any received frame, the PING ACK included, proves liveness (as Go's
    // ReadIdleTimeout): one silent interval sends a PING, and the session
    // fails only when no input arrived during the interval after it. Input is
    // compared with when the PING was sent, not with the timer's firing time,
    // which may trail its deadline.
    void check_liveness(std::uint64_t generation) noexcept;

    void drain_output_batch(std::string& output);

    [[nodiscard]] bool feed(std::string_view bytes_value);

    void drain();

    // Every input batch and completed write may close streams or apply peer
    // SETTINGS; only a grown request capacity wakes capacity waiters.
    void publish_state() noexcept;

    void fail(std::uint64_t generation, const client_transport_result& transport, std::exception_ptr failure) noexcept;

    void finish_task(std::uint64_t generation) noexcept;

    struct task_guard final {
        http2_client_session& session_;
        std::uint64_t generation_;
        ~task_guard();
    };

    [[nodiscard]] task<void> run_reader(std::uint64_t generation);

    [[nodiscard]] task<void> run_writer(std::uint64_t generation);

    http_client_connection& handler_;
    client_tcp_transport& transport_;
    task_scope& tasks_;
    const worker_ref& worker_;
    std::optional<timeout_duration> ping_interval_;
    std::optional<::ruvia::http2_connection> connection_;
    http_io_buffer read_buffer_;
    std::string write_buffer_;
    worker_signal write_signal_;
    worker_signal state_signal_;
    worker_signal capacity_signal_;
    std::uint64_t generation_{0};
    std::size_t session_tasks_{0};
    std::uint64_t input_reads_{0};
    // Request-stream capacity at the last publish_state().
    std::size_t request_capacity_{0};
    // When the reader last received bytes, while ping_interval_ is set.
    std::chrono::steady_clock::time_point last_input_{};
    // When the outstanding liveness PING was queued.
    std::chrono::steady_clock::time_point ping_sent_at_{};
    // The generation's end once begin_close() flushed its GOAWAY.
    client_transport_result close_result_{};
    bool failed_{false};
    bool draining_{false};
    bool writing_{false};
    // begin_close() is pending for the current generation.
    bool closing_{false};
    // A liveness PING is outstanding: no input arrived since ping_sent_at_.
    bool ping_pending_{false};
    // Last: destroyed first, before any state their completions read.
    worker_timer_registration close_timer_;
    worker_timer_registration ping_timer_;
};
#endif

}  // namespace ruvia::detail
