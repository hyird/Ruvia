#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <string>
#include <string_view>

#include "ruvia/http_header.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "transport/tcp/client_tcp_transport.h"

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
class http_client_output_queue;
struct http2_client_stream;

[[nodiscard]] bool http2_stream_write_stopped(const http2_client_stream& stream, const http_client_output_queue* output) noexcept;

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
    http2_client_session(http_client_connection& handler, client_tcp_transport& transport, task_group& tasks, const worker_ref& worker_value, std::optional<timeout_duration> ping_interval);
    http2_client_session(http_client_connection&, client_tcp_transport&, task_group&, worker_ref&&, std::optional<timeout_duration>) = delete;

    http2_client_session(const http2_client_session&) = delete;
    http2_client_session& operator=(const http2_client_session&) = delete;

    [[nodiscard]] task<http2_client_session_start_result> start(http2_client_options options, const operation_deadline& timeout);

    [[nodiscard]] ::ruvia::http2_connection& connection() noexcept;
    [[nodiscard]] bool has_connection() const noexcept;
    [[nodiscard]] bool usable() const noexcept;
    [[nodiscard]] std::size_t available_request_streams(std::size_t local_limit) const noexcept;

    [[nodiscard]] bool running() const noexcept;
    [[nodiscard]] bool failed() const noexcept;
    [[nodiscard]] bool draining() const noexcept;
    [[nodiscard]] bool writing() const noexcept;
    [[nodiscard]] bool closing() const noexcept;
    [[nodiscard]] std::uint64_t generation() const noexcept;
    [[nodiscard]] std::uint64_t input_reads() const noexcept;
    void mark_draining() noexcept;
    void wake_writer() noexcept;
    [[nodiscard]] worker_signal& state_signal() noexcept;
    [[nodiscard]] worker_signal& capacity_signal() noexcept;

    void fail(const client_transport_result& transport, std::exception_ptr failure = {}) noexcept;
    bool begin_close(const client_transport_result& transport) noexcept;
    void submit_reset(http_stream_id stream_id, http2_error_code error = http2_error_code::cancel) noexcept;

    [[nodiscard]] task<http2_client_data_status> send_data(http2_client_stream& stream, std::string_view bytes, http_stream_end end_stream, std::size_t chunk_bytes, const http_client_output_queue* output = nullptr);
    [[nodiscard]] task<http2_client_data_status> finish_request(const http2_client_stream& stream, const http_header_block& trailers, const http_client_output_queue* output = nullptr);
    [[nodiscard]] bool output_flushed(std::size_t end_offset) const noexcept;
    [[nodiscard]] task<void> wait_output_flushed(const http2_client_stream& stream, const http_client_output_queue* output = nullptr);

    void reset() noexcept;

private:
    static constexpr std::size_t read_buffer_bytes = 16384;
    static constexpr std::size_t write_batch_bytes = 4 * http2_default_max_frame_size + 4096;

    [[nodiscard]] bool ended(std::uint64_t generation) const noexcept;
    [[nodiscard]] std::size_t output_end_offset() const noexcept;
    [[nodiscard]] http_finish_status submit_request_finish(http_stream_id stream_id, const http_header_block& trailers);
    [[nodiscard]] task<void> wait_output_flushed(std::uint64_t generation, const http2_client_stream& stream, const http_client_output_queue* output);
    [[nodiscard]] bool should_wait_for_send_window(std::uint64_t generation, const http2_client_stream& stream, const http_client_output_queue* output) const noexcept;

    void schedule_ping(std::uint64_t generation, std::chrono::steady_clock::time_point deadline);
    void check_liveness(std::uint64_t generation) noexcept;
    void drain_output_batch(std::string& output);
    [[nodiscard]] bool feed(std::string_view bytes_value);
    void drain();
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
    task_group& tasks_;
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
    std::size_t request_capacity_{0};
    std::size_t written_bytes_{};
    std::chrono::steady_clock::time_point last_input_{};
    std::chrono::steady_clock::time_point ping_sent_at_{};
    client_transport_result close_result_{};
    std::exception_ptr close_failure_;
    bool failed_{false};
    bool draining_{false};
    bool writing_{false};
    bool closing_{false};
    bool ping_pending_{false};
    // Last: destroyed first, before any state their completions read.
    worker_timer_registration close_timer_;
    worker_timer_registration ping_timer_;
};
#endif

}  // namespace ruvia::detail
