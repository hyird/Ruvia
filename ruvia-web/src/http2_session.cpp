#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include <asio/any_io_executor.hpp>
#include <asio/bind_executor.hpp>
#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/ip/tcp.hpp>

#include "connection_lifecycle.h"
#include "connection_scanner.h"
#include "context_access.h"
#include "http1_session_state.h"
#include "http_client_pool.h"
#include "http_request_admission.h"
#include "inbound_buffer_ops.h"
#include "multiplexed_session.h"
#include "response_coding_policy.h"
#include "response_file.h"
#include "route_stream_dispatch.h"
#include "route_table.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/event_loop.h"
#include "ruvia/function_ref.h"
#include "ruvia/http2_connection.h"
#include "ruvia/http_content_negotiation.h"
#include "ruvia/http_error.h"
#include "ruvia/http_header.h"
#include "ruvia/http_request.h"
#include "ruvia/http_request_body_failure.h"
#include "ruvia/http_response.h"
#include "ruvia/http_response_stream.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/middleware.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/request_stream.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/streaming.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/websocket_handshake.h"
#include "ruvia/worker_signal.h"
#include "server_options.h"
#include "server_socket_stream.h"
#include "transport_stream_end.h"
#include "worker_connections.h"

namespace ruvia::detail {

inline constexpr std::size_t http2_data_output_credit_bytes = 16 * 1024;
inline constexpr std::size_t http2_data_output_credit_slots = 4;

// Four frame-sized DATA reservations bound encoded DATA at 64 KiB per
// connection through socket completion. HTTP/2 control frames have independent
// protocol output storage and are deliberately not included in this bound.
class http2_data_output_budget final {
public:
    explicit http2_data_output_budget(const worker_ref& worker_value) :
        changed_(worker_value) {}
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

        [[nodiscard]] bool try_acquire(http_stream_id stream_id) noexcept {
            if (budget_.try_acquire(stream_id, waiting_)) {
                leave_wait();
                return true;
            }
            if (!std::exchange(waiting_, true)) {
                ++budget_.waiting_streams_;
            }
            return false;
        }

    private:
        void leave_wait() noexcept {
            if (std::exchange(waiting_, false)) {
                --budget_.waiting_streams_;
                // Only the last remaining waiter becomes newly eligible to
                // reuse a held stream's otherwise idle slots.
                if (budget_.waiting_streams_ == 1 && std::ranges::find(budget_.held_, 0) != budget_.held_.end()) {
                    budget_.changed_.notify();
                }
            }
        }

        http2_data_output_budget& budget_;
        bool waiting_{false};
    };

    [[nodiscard]] bool try_acquire(http_stream_id stream_id, bool counted_waiter) noexcept {
        if (waiting_streams_ > static_cast<std::size_t>(counted_waiter) && std::ranges::find(held_, stream_id) != held_.end()) {
            return false;
        }
        for (std::size_t i = 0; i < held_.size(); ++i) {
            if (held_[i] == 0) {
                held_[i] = stream_id;
                admission_order_[admission_order_size_++] = static_cast<std::uint8_t>(i);
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] std::size_t try_acquire_up_to(http_stream_id stream_id, std::size_t max_slots) noexcept {
        if (max_slots == 0) {
            return 0;
        }
        if (waiting_streams_ != 0) {
            return try_acquire(stream_id, false) ? 1 : 0;
        }
        std::size_t acquired = 0;
        for (std::size_t i = 0; i < held_.size() && acquired < max_slots; ++i) {
            if (held_[i] == 0) {
                held_[i] = stream_id;
                admission_order_[admission_order_size_++] = static_cast<std::uint8_t>(i);
                ++acquired;
            }
        }
        return acquired;
    }

    void commit_acquired_slots(http_stream_id stream_id, std::size_t acquired_slots, std::size_t consumed_bytes) noexcept {
        if (acquired_slots == 0) {
            return;
        }
        std::array<std::size_t, http2_data_output_credit_slots> slots{};
        std::size_t found = 0;
        for (auto pos = admission_order_size_; pos != 0 && found < acquired_slots; --pos) {
            const auto slot = static_cast<std::size_t>(admission_order_[pos - 1]);
            if (held_[slot] == stream_id && progress_[slot].queued_ == 0 && progress_[slot].in_flight_ == 0) {
                slots[acquired_slots - 1 - found] = slot;
                ++found;
            }
        }
        if (found != acquired_slots) {
            std::terminate();
        }
        std::size_t remaining = consumed_bytes;
        for (std::size_t idx = 0; idx < acquired_slots; ++idx) {
            const auto slot = slots[idx];
            const auto chunk = (std::min)(remaining, http2_data_output_credit_bytes);
            if (chunk != 0) {
                progress_[slot].queued_ = chunk;
                remaining -= chunk;
            } else {
                clear(slot);
            }
        }
        if (remaining != 0) {
            std::terminate();
        }
    }

    [[nodiscard]] worker_signal::wait_operation wait() & {
        return changed_.wait();
    }
    worker_signal::wait_operation wait() && = delete;

    void release(http_stream_id stream_id) noexcept {
        for (std::size_t i = 0; i < held_.size(); ++i) {
            if (held_[i] == stream_id) {
                cancelled_[i] = true;
                if (progress_[i].queued_ == 0 && progress_[i].in_flight_ == 0) {
                    clear(i);
                }
            }
        }
    }

    void note_data_submitted(http_stream_id stream_id, std::size_t bytes_value) noexcept {
        if (bytes_value == 0) {
            return;
        }
        for (auto position = admission_order_size_; position != 0; --position) {
            const auto i = admission_order_[position - 1];
            if (held_[i] == stream_id && progress_[i].queued_ == 0 && progress_[i].in_flight_ == 0) {
                progress_[i].queued_ = bytes_value;
                return;
            }
        }
        std::terminate();
    }

    void note_data_output(http_stream_id stream_id, std::size_t bytes_value) noexcept {
        // DATA bytes retain their order within each stream, even when other
        // streams' frames interleave or one batch contains several reservations.
        for (std::size_t position = 0; position < admission_order_size_ && bytes_value != 0; ++position) {
            const auto i = admission_order_[position];
            if (held_[i] == stream_id) {
                const auto emitted = std::min(bytes_value, progress_[i].queued_);
                progress_[i].queued_ -= emitted;
                progress_[i].in_flight_ += emitted;
                bytes_value -= emitted;
            }
        }
        if (bytes_value != 0) {
            std::terminate();
        }
    }

    // Stream removal is not evidence that serialized DATA crossed the socket.
    void release_and_reconcile(http_stream_id stream_id, const ruvia::http2_connection& connection) noexcept {
        release(stream_id);
        reconcile(connection, false);
    }

    void reconcile(const ruvia::http2_connection& connection, bool socket_write_completed) noexcept {
        for (std::size_t i = 0; i < held_.size(); ++i) {
            const auto stream_id = held_[i];
            if (stream_id == 0) {
                continue;
            }
            auto& progress = progress_[i];
            if (socket_write_completed) {
                progress.in_flight_ = 0;
            }
            if (cancelled_[i] && progress.queued_ != 0 && connection.pending_data_output_bytes(stream_id) == 0) {
                progress.queued_ = 0;
            }
            if (progress.queued_ == 0 && progress.in_flight_ == 0) {
                clear(i);
            }
        }
    }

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

    void clear(std::size_t i) noexcept {
        held_[i] = 0;
        progress_[i] = {};
        cancelled_[i] = false;
        std::size_t position = 0;
        while (position < admission_order_size_ && admission_order_[position] != i) {
            ++position;
        }
        if (position == admission_order_size_) {
            std::terminate();
        }
        for (; position + 1 < admission_order_size_; ++position) {
            admission_order_[position] = admission_order_[position + 1];
        }
        --admission_order_size_;
        changed_.notify();
    }

    worker_signal changed_;
    std::array<http_stream_id, http2_data_output_credit_slots> held_{};
    std::array<credit_progress, http2_data_output_credit_slots> progress_{};
    std::array<bool, http2_data_output_credit_slots> cancelled_{};
    std::array<std::uint8_t, http2_data_output_credit_slots> admission_order_{};
    std::size_t admission_order_size_{0};
    std::size_t waiting_streams_{0};
};

// Web-side state of one HTTP/2 stream: the shared request stream state plus
// the owned request head and, for a pushed stream, its parent.
class http2_sans_io_stream_runtime final : public multiplexed_request_stream_state {
public:
    // The owning table resolves metadata and body resources before construction.
    explicit http2_sans_io_stream_runtime(http_stream_id stream_id, inbound_buffer_account* inbound = nullptr) noexcept :
        multiplexed_request_stream_state(inbound),
        stream_id_(stream_id) {}
    ~http2_sans_io_stream_runtime() {
        // Return any held receive credit when the stream runtime retires.
        discard_body();
    }

    void bind_push_parent(http_stream_id id) noexcept {
        push_parent_ = id;
    }
    [[nodiscard]] http_stream_id push_parent() const noexcept {
        return push_parent_;
    }
    [[nodiscard]] http_stream_id stream_id() const noexcept {
        return stream_id_;
    }
    void mark_response_ended() noexcept {
        response_ended_ = true;
    }
    [[nodiscard]] bool response_ended() const noexcept {
        return response_ended_;
    }

    [[nodiscard]] bool hold_request_head(http2_request_head_event&& request_head) noexcept {
        if (request_head_ || request_head.stream_id() != stream_id_) {
            return false;
        }
        request_head_.emplace(std::move(request_head));
        return true;
    }

    [[nodiscard]] http2_request_head_event* request_head() & noexcept RUVIA_LIFETIMEBOUND {
        return request_head_ ? &*request_head_ : nullptr;
    }
    http2_request_head_event* request_head() && = delete;

private:
    http_stream_id stream_id_;
    http_stream_id push_parent_{};
    bool response_ended_{false};
    std::optional<http2_request_head_event> request_head_;
};

// Stable per-stream Web runtime storage. The common multiplexing case uses inline
// slots; overflow objects are PMR-owned and remain stable when the pointer vector
// compacts, so request body views and dispatch signal references cannot be invalidated
// by another stream being admitted or erased.
class http2_sans_io_stream_runtime_table final {
public:
    explicit http2_sans_io_stream_runtime_table(multiplexed_session_termination& termination, inbound_buffer_account* body_account = nullptr) noexcept :
        termination_(termination),
        body_account_(body_account) {}

    [[nodiscard]] http2_sans_io_stream_runtime* find(http_stream_id stream_id) noexcept {
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto idx = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_ids_[idx] == stream_id) {
                return &*inline_[idx];
            }
        }
        for (auto& runtime : overflow_) {
            if (runtime != nullptr && runtime->stream_id() == stream_id) {
                return runtime.get();
            }
        }
        return nullptr;
    }

    // The dispatch signal of a stream that has one. A stream with no runtime,
    // or one admitted but not yet dispatched, has nothing to wake.
    [[nodiscard]] multiplexed_stream_signal* signal_for(http_stream_id stream_id) noexcept {
        auto* runtime = find(stream_id);
        return runtime != nullptr ? runtime->signal() : nullptr;
    }

    [[nodiscard]] const http2_sans_io_stream_runtime* find(http_stream_id stream_id) const noexcept {
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto idx = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_ids_[idx] == stream_id) {
                return &*inline_[idx];
            }
        }
        for (const auto& runtime : overflow_) {
            if (runtime != nullptr && runtime->stream_id() == stream_id) {
                return runtime.get();
            }
        }
        return nullptr;
    }

    // Protocol admission is already committed before Web attaches application
    // runtime state. The HTTP stream identifier is sufficient here; this table
    // does not retain or inspect protocol stream storage.
    [[nodiscard]] http2_sans_io_stream_runtime& ensure_accepted(http_stream_id stream_id) {
        if (auto* existing = find(stream_id)) {
            return *existing;
        }
        if (inline_active_mask_ != 0xFFU) {
            const auto idx = static_cast<std::size_t>(std::countr_one(inline_active_mask_));
            inline_[idx].emplace(stream_id, body_account_);
            inline_ids_[idx] = stream_id;
            inline_active_mask_ |= static_cast<std::uint8_t>(1U << idx);
            ++size_;
            return *inline_[idx];
        }
        auto runtime = std::make_unique<http2_sans_io_stream_runtime>(stream_id, body_account_);
        auto* result_value = runtime.get();
        overflow_.push_back(std::move(runtime));
        ++size_;
        return *result_value;
    }

    [[nodiscard]] multiplexed_stream_signal* begin_dispatch(http_stream_id stream_id, const worker_ref& worker_value) {
        auto* runtime = find(stream_id);
        if (runtime == nullptr) {
            return nullptr;
        }
        return runtime->begin_dispatch(worker_value, termination_);
    }
    multiplexed_stream_signal* begin_dispatch(http_stream_id, worker_ref&&) = delete;

    [[nodiscard]] bool mark_tunnel(http_stream_id stream_id) noexcept {
        auto* runtime = find(stream_id);
        if (runtime == nullptr || runtime->tunnel()) {
            return false;
        }
        runtime->mark_tunnel();
        ++tunnel_count_;
        return true;
    }

    // `now_ms` is the time of the read that carried the request head.
    void mark_request_body_open(http_stream_id stream_id, std::int64_t now_ms) noexcept {
        if (auto* runtime = find(stream_id)) {
            runtime->mark_request_body_open(now_ms);
        }
    }

    void mark_request_body_closed(http_stream_id stream_id) noexcept {
        if (auto* runtime = find(stream_id)) {
            runtime->mark_request_body_closed();
        }
    }

    [[nodiscard]] bool remove(http_stream_id stream_id) noexcept {
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto idx = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_ids_[idx] == stream_id) {
                account_removal(*inline_[idx]);
                inline_active_mask_ &= static_cast<std::uint8_t>(~(1U << idx));
                inline_ids_[idx] = 0;
                inline_[idx].reset();
                --size_;
                return true;
            }
        }
        for (std::size_t i = 0; i < overflow_.size(); ++i) {
            if (overflow_[i] == nullptr || overflow_[i]->stream_id() != stream_id) {
                continue;
            }
            account_removal(*overflow_[i]);
            if (i + 1 != overflow_.size()) {
                overflow_[i] = std::move(overflow_.back());
            }
            overflow_.pop_back();
            --size_;
            return true;
        }
        return false;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] std::size_t tunnel_count() const noexcept {
        return tunnel_count_;
    }

    template <typename callback>
    void for_each(callback&& callback_value) {
        for (auto mask = inline_active_mask_; mask != 0; mask &= static_cast<std::uint8_t>(mask - 1U)) {
            const auto idx = static_cast<std::size_t>(std::countr_zero(mask));
            if (inline_[idx]) {
                callback_value(*inline_[idx]);
            }
        }
        for (auto& runtime : overflow_) {
            if (runtime != nullptr) {
                callback_value(*runtime);
            }
        }
    }

private:
    static constexpr std::size_t inline_capacity = 8;
    static_assert(inline_capacity == 8);
    using overflow_runtime_type = std::unique_ptr<http2_sans_io_stream_runtime>;

    void account_removal(const http2_sans_io_stream_runtime& runtime) noexcept {
        if (runtime.tunnel()) {
            --tunnel_count_;
        }
    }

    multiplexed_session_termination& termination_;
    inbound_buffer_account* body_account_{nullptr};
    std::array<http_stream_id, inline_capacity> inline_ids_{};
    std::uint8_t inline_active_mask_{0};
    std::array<std::optional<http2_sans_io_stream_runtime>, inline_capacity> inline_{};
    std::vector<overflow_runtime_type> overflow_;
    std::size_t size_{0};
    std::size_t tunnel_count_{0};
};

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

struct http2_stream_data_submit_result final {
    http_data_submit_result progress_{};
    // Only invalid_state or content_length_exceeded; no bytes were consumed.
    std::optional<http2_stream_data_write_status> failure_{};
};

// One synchronous DATA submission. The caller already owns output credit for
// nonempty bytes and keeps the payload alive. Records consumed credit, releases
// unused credit on every exit, and wakes the socket writer even on exceptions.
[[nodiscard]] http2_stream_data_submit_result submit_http2_stream_data(ruvia::http2_connection& connection, http_stream_id stream_id, worker_signal& write_signal, http2_data_output_budget& output_budget, std::string_view bytes, http2_end_stream end_stream);

// Submits caller-owned input with a credit-sized payload allowance, retaining
// each unconsumed suffix until window and output credit are available.
// An empty END_STREAM takes no output credit but, like any DATA frame, waits
// for both send windows to be positive. The caller keeps bytes alive.
[[nodiscard]] task<http2_stream_data_write_status> write_http2_stream_data(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal* signal, worker_signal& write_signal, http2_data_output_budget& output_budget, std::string_view bytes, http2_end_stream end_stream, const bool* aborted = nullptr);

}  // namespace ruvia::detail

namespace ruvia {
class http_response;
class http_buffered_response_write_plan;
}  // namespace ruvia

namespace ruvia::detail {
enum class http2_stream_data_write_status : std::uint8_t;
class http2_sans_io_session_engine;
class http2_sans_io_stream_runtime_table;

// Streams of one connection that may open or read a file body on the blocking
// pool at once. The rest wait holding no read buffer and no pool task. Equal
// to the DATA output credit slots: more concurrent reads could not be
// submitted any sooner.
inline constexpr std::size_t http2_file_read_slots = http2_data_output_credit_slots;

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
    http2_buffered_response_writer(http2_sans_io_session_engine& session, ruvia::http2_connection& connection, http2_sans_io_stream_runtime_table& stream_runtimes, worker_signal& write_signal, http2_data_output_budget& output_budget, response_file_io file_io);

    http2_buffered_response_writer(const http2_buffered_response_writer&) = delete;
    http2_buffered_response_writer& operator=(const http2_buffered_response_writer&) = delete;
    http2_buffered_response_writer(http2_buffered_response_writer&&) = delete;
    http2_buffered_response_writer& operator=(http2_buffered_response_writer&&) = delete;

    [[nodiscard]] bool try_write_prepared_sync(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status);
    [[nodiscard]] task<multiplexed_buffered_response_write_result> finish_remaining_body(http_stream_id stream_id, std::string_view remaining_body, http_status_code committed_status);
    [[nodiscard]] task<multiplexed_buffered_response_write_result> write(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan);

private:
    struct stream_adapter;

    [[nodiscard]] task<http2_stream_data_write_status> write_data(http_stream_id stream_id, std::string_view chunk, http2_end_stream end_stream);
    [[nodiscard]] bool try_submit_memory_body_sync(http_stream_id stream_id, std::string_view& body);
    [[nodiscard]] bool stream_ended(http_stream_id stream_id) const noexcept;
    void wake_writer() noexcept;

    http2_sans_io_session_engine& session_;
    ruvia::http2_connection& connection_;
    http2_sans_io_stream_runtime_table& stream_runtimes_;
    worker_signal& write_signal_;
    http2_data_output_budget& output_budget_;
    response_file_io file_io_;
    multiplexed_file_read_limiter file_reads_;
};

class route_table;

// Same-executor session state. Writer submission is recorded before co_spawn
// can invoke completion inline; completion remains true before reader stopping.
class http2_sans_io_session_lifecycle final {
public:
    [[nodiscard]] bool write_failed() const noexcept {
        return write_failed_;
    }

    [[nodiscard]] bool stopping() const noexcept {
        return stopping_;
    }

    [[nodiscard]] bool writer_join_pending() const noexcept {
        return writer_ == writer_state::submitted;
    }

    void mark_writer_submitted() noexcept {
        if (writer_ != writer_state::not_submitted) {
            std::terminate();
        }
        writer_ = writer_state::submitted;
    }

    void mark_writer_launch_failed() noexcept {
        if (writer_ == writer_state::submitted) {
            writer_ = writer_state::not_submitted;
        }
    }

    void mark_write_failed() noexcept {
        write_failed_ = true;
    }

    void begin_stopping() noexcept {
        stopping_ = true;
    }

    void mark_writer_done() noexcept {
        if (writer_ != writer_state::submitted) {
            std::terminate();
        }
        writer_ = writer_state::completed;
    }

    void record_writer_failure(std::exception_ptr failure) noexcept {
        if (writer_failure_ == nullptr) {
            writer_failure_ = std::move(failure);
        }
    }

    void rethrow_writer_failure() const {
        if (writer_failure_ != nullptr) {
            std::rethrow_exception(writer_failure_);
        }
    }

private:
    enum class writer_state : std::uint8_t { not_submitted,
        submitted,
        completed };
    writer_state writer_{writer_state::not_submitted};
    bool write_failed_{false};
    bool stopping_{false};
    std::exception_ptr writer_failure_;
};
// Transport-independent application driver for one HTTP/2 connection. The
// transport wrapper owns only socket/TLS reads and writes; protocol event
// dispatch, route execution, stream lifetime, and joins compile once.
class http2_sans_io_session_engine final {
public:
    http2_sans_io_session_engine(asio::any_io_executor executor, asio::ip::tcp::socket& socket, const route_table& routes_value, http2_sans_io_session_context session_value);

    http2_sans_io_session_engine(const http2_sans_io_session_engine&) = delete;
    http2_sans_io_session_engine& operator=(const http2_sans_io_session_engine&) = delete;
    http2_sans_io_session_engine(http2_sans_io_session_engine&&) = delete;
    http2_sans_io_session_engine& operator=(http2_sans_io_session_engine&&) = delete;

    void drain_events();
    [[nodiscard]] http2_feed_status feed_and_drain(std::string_view bytes);

    [[nodiscard]] bool wants_write() const noexcept;
    void take_output(std::string& output);
    [[nodiscard]] bool write_failed() const noexcept;
    [[nodiscard]] bool writer_should_exit() const noexcept;
    [[nodiscard]] worker_signal::wait_operation wait_for_write();
    void writer_write_failed(std::error_code error) noexcept;
    void output_write_completed() noexcept;
    void writer_submitting() noexcept;
    void writer_launch_failed() noexcept;
    void writer_completed(std::exception_ptr exception) noexcept;

    [[nodiscard]] bool connection_failed() const noexcept;
    [[nodiscard]] bool terminated() const noexcept;
    // The drain completed: the final GOAWAY was written and either every stream
    // ended, or a timeout's drain reached its bound with the write side idle and
    // the remaining streams were cancelled.
    [[nodiscard]] bool drain_finished() const noexcept;
    // The peer ended its input (TCP FIN or TLS close_notify): it can open no
    // further stream, so the final GOAWAY is queued for the writer to flush
    // before the session ends (RFC 9113 §6.8). In-flight streams are cancelled
    // with the session; their responses are not completed.
    void peer_input_ended() noexcept;
    void set_inactivity_phase() noexcept;
    // Feeds one socket read. Only input that advanced a stream, or input the
    // preface or an unfinished header block still owes (bounded by the
    // initial-read clocks), renews the inactivity clock: PING, SETTINGS,
    // WINDOW_UPDATE or PRIORITY traffic alone cannot hold an idle connection.
    [[nodiscard]] http2_feed_status feed_read(std::string_view bytes);
    // The connection's scanner entry: the reader times its phases, the
    // writer runs the entry's write stall clock around each socket write.
    [[nodiscard]] connection_scanner::entry& scanner_entry() const noexcept {
        return session_.scanner_entry();
    }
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
    [[nodiscard]] task<void> finish();

private:
    void reset_event_stream(http_stream_id stream_id, http2_error_code error) noexcept;
    [[nodiscard]] http2_sans_io_stream_runtime* resolve_stream_route(const http2_request_head_event& message_head);
    void on_message_head(http2_request_head_event& message_head);
    void on_body_chunk(http_stream_data_event& body_chunk);
    void on_tunnel_data(http_stream_data_event& tunnel_data);
    void on_tunnel_end(const http2_tunnel_end_event& tunnel_end) noexcept;
    void on_message_end(http_stream_message_end_event& message_end);
    void on_stream_closed(const http_stream_closed_event& stream_closed) noexcept;
    [[nodiscard]] bool push_request(http_stream_id associated_stream_id, http_request_head_view request);
    [[nodiscard]] task<void> dispatch_one(http_stream_id stream_id);
    [[nodiscard]] bool admit_stream(http_stream_id stream_id);
    void remove_stream_runtime(http_stream_id stream_id) noexcept;
    // Scanner tick: resets each stream whose request body outlasted
    // request_body_timeout_ / body_completion_timeout_, or whose send-window
    // wait outlasted write_timeout_. Other streams are unaffected.
    void expire_stream_deadlines(std::int64_t now_ms) noexcept;
    void request_drain() noexcept;
    void begin_drain() noexcept;
    void arm_drain_timer() noexcept;
    void drain_timer_expired() noexcept;
    void finish_drain_if_ready() noexcept;

    asio::any_io_executor executor_;
    asio::ip::tcp::socket& socket_;
    const route_table& routes_;
    http2_sans_io_session_context session_;
    inbound_buffer_account inbound_buffers_;
    context_services base_services_;
    std::string_view remote_address_;
    ruvia::http2_connection connection_;
    worker_signal write_signal_;
    http2_data_output_budget output_budget_;
    worker_signal handler_finished_;
    worker_signal writer_finished_;
    http2_sans_io_session_lifecycle lifecycle_;
    multiplexed_session_termination termination_;
    http_request_admission_policy admission_policy_;
    http2_sans_io_stream_runtime_table stream_runtimes_;
    http2_buffered_response_writer buffered_response_writer_;
    std::size_t active_handler_tasks_{0};
    std::size_t accepted_request_heads_{0};
    bool drain_finished_{};
    // A batch removed from protocol output still belongs to the socket writer.
    bool output_write_in_flight_{};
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

namespace {

// Streaming request-body reader for the sans-I/O session; the body_reader facade wraps
// it for handler consumption.
// Admission always binds the runtime-owned signal before this facade can exist.
class http2_sans_io_request_body_reader final : public multiplexed_request_body_reader_base<http2_sans_io_request_body_reader> {
public:
    static constexpr const char* terminated_error_message = "HTTP/2 connection ended during body read";
    static constexpr const char* reset_error_message = "HTTP/2 request stream reset during body read";

    // continue_output is non-null when the request carries a pending
    // 100-continue expectation: the first read sends it, as the HTTP/1 reader
    // does, so an unread content never prompts the client to send it.
    http2_sans_io_request_body_reader(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_request_stream_state& state, multiplexed_stream_signal& signal, worker_signal& write_signal, http_interim_response_output* continue_output) noexcept :
        multiplexed_request_body_reader_base(state, signal, continue_output),
        connection_(connection),
        stream_id_(stream_id),
        write_signal_(write_signal) {}

private:
    friend class multiplexed_request_body_reader_base<http2_sans_io_request_body_reader>;

    [[nodiscard]] bool stream_aborted() const noexcept {
        return !state_.body_queue().ended() && connection_.stream_receive_status(stream_id_) == http2_stream_receive_status::closed;
    }

    [[nodiscard]] std::string_view pop_chunk() noexcept {
        const auto chunk = state_.body_queue().pop();
        // pop() returns the previous chunk's receive-window credit; the
        // resulting WINDOW_UPDATE must reach the socket even if this reader
        // now suspends while the peer is blocked on that window.
        if (connection_.wants_write()) {
            write_signal_.notify();
        }
        return chunk;
    }

    ruvia::http2_connection& connection_;
    http_stream_id stream_id_;
    worker_signal& write_signal_;
};

class http2_sans_io_response_stream_sink final : public multiplexed_response_stream_sink_base<http2_sans_io_response_stream_sink, http2_sans_io_stream_runtime> {
public:
    http2_sans_io_response_stream_sink(ruvia::http2_connection& connection, http_stream_id stream_id, http2_sans_io_stream_runtime& stream_runtime, worker_signal& write_signal, multiplexed_stream_signal& stream_signal, http2_data_output_budget& output_budget, http_known_method request_method, worker_codecs& codecs, http_response_coding_selection response_coding, const compression_config* compression, const http_cors_policy* cors) noexcept :
        multiplexed_response_stream_sink_base(stream_runtime, stream_signal, request_method, codecs, response_coding, compression, cors),
        connection_(connection),
        stream_id_(stream_id),
        write_signal_(write_signal),
        output_budget_(output_budget) {}

private:
    friend class multiplexed_response_stream_sink_base<http2_sans_io_response_stream_sink, http2_sans_io_stream_runtime>;

    static constexpr const char* terminated_error_message = "HTTP/2 connection ended during response stream";
    static constexpr const char* sleep_terminated_error_message = "HTTP/2 connection ended during sleep";
    static constexpr const char* reset_error_message = "HTTP/2 response stream reset";
    static constexpr const char* sleep_reset_error_message = "HTTP/2 response stream reset during sleep";

    [[nodiscard]] bool stream_aborted() const noexcept {
        return connection_.stream_aborted(stream_id_);
    }

    void wake_writer() noexcept {
        write_signal_.notify();
    }

    [[nodiscard]] http_response_stream_commit_plan submit_streaming_head(http_response&& response, http_response_trailer_intent trailer_intent) {
        const auto head_result = connection_.submit_streaming_response_head(stream_id_, std::move(response), trailer_intent);
        if (head_result) {
            if (head_result->head_disposition() == http_response_stream_head_disposition::message_ended) {
                stream_.mark_response_ended();
            }
            return *head_result;
        }
        const auto head_error = head_result.error();
        if (head_error == ruvia::http_response_head_error::peer_stream_limit_reached) {
            // A promised push whose stream the client's concurrency limit
            // cannot admit is cancelled; the connection is unaffected.
            (void)connection_.submit_reset(stream_id_, ruvia::http2_error_code::cancel);
            wake_writer();
        }
        if (head_error == ruvia::http_response_head_error::closed || head_error == ruvia::http_response_head_error::peer_stream_limit_reached) {
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
        }
        throw std::logic_error("HTTP/2 streaming response head submission failed");
    }

    [[nodiscard]] task<http2_stream_data_write_status> write_encoded_data(std::string_view chunk) {
        return write_http2_stream_data(connection_, stream_id_, &signal_, write_signal_, output_budget_, chunk, http2_end_stream::keep_open);
    }

    void check_encoded_data_write(http2_stream_data_write_status status) {
        switch (status) {
            case http2_stream_data_write_status::completed:
                return;
            case http2_stream_data_write_status::session_terminated:
                throw inbound_transport_error(signal_.terminal_error(), terminated_error_message);
            case http2_stream_data_write_status::local_aborted:
            case http2_stream_data_write_status::peer_closed:
                throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
            case http2_stream_data_write_status::invalid_state:
                throw std::logic_error("invalid HTTP/2 response stream DATA state");
            case http2_stream_data_write_status::content_length_exceeded:
                throw std::length_error("HTTP/2 response exceeds Content-Length");
        }
    }

    task<void> finish_stream_response(const http_response_trailer_section& trailer_section) {
        // An empty trailer section ends the stream with an empty DATA frame,
        // which needs both send windows open (RFC 9113 §6.9).
        for (;;) {
            http_finish_status result_value{};
            try {
                result_value = connection_.finish_response(stream_id_, trailer_section);
            } catch (...) {
                wake_writer();
                throw;
            }
            wake_writer();
            if (result_value == http_finish_status::accepted) {
                stream_.mark_response_ended();
                co_return;
            }
            if (result_value == http_finish_status::invalid_message) {
                throw std::invalid_argument("HTTP/2 response cannot end: incomplete Content-Length or oversized trailer section");
            }
            if (result_value == http_finish_status::backpressured && co_await await_http2_send_window(connection_, stream_id_, &signal_)) {
                continue;
            }
            throw_if_terminated();
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), reset_error_message);
        }
    }

    ruvia::http2_connection& connection_;
    http_stream_id stream_id_;
    worker_signal& write_signal_;
    http2_data_output_budget& output_budget_;
};

// Duplex CONNECT transport driven by one HTTP/2 session reader and writer.
// Queued input retains its receive-window credit until the application consumes it.
class http2_sans_io_tunnel_transport final : public multiplexed_tunnel_transport_base<http2_sans_io_tunnel_transport> {
public:
    http2_sans_io_tunnel_transport(http2_sans_io_session_engine& engine, ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_request_body_queue& body_queue, multiplexed_stream_signal& signal, worker_signal& write_signal, http2_data_output_budget& output_budget) noexcept :
        multiplexed_tunnel_transport_base(signal),
        engine_(engine),
        connection_(connection),
        stream_id_(stream_id),
        body_queue_(body_queue),
        write_signal_(write_signal),
        output_budget_(output_budget) {}

    [[nodiscard]] task<std::error_code> write_bytes(std::string_view bytes_value, http_stream_end disposition) {
        const auto terminal = disposition == http_stream_end::end ? http2_end_stream::end_stream : http2_end_stream::keep_open;
        const auto status = co_await write_http2_stream_data(connection_, stream_id_, &signal_, write_signal_, output_budget_, bytes_value, terminal, &aborted_);
        switch (status) {
            case http2_stream_data_write_status::completed:
                if (disposition == http_stream_end::end) {
                    engine_.mark_stream_response_ended(stream_id_);
                }
                co_return std::error_code{};
            case http2_stream_data_write_status::local_aborted:
                co_return std::make_error_code(std::errc::operation_canceled);
            case http2_stream_data_write_status::session_terminated:
                co_return signal_.terminal_error();
            case http2_stream_data_write_status::peer_closed:
                co_return std::make_error_code(std::errc::connection_reset);
            case http2_stream_data_write_status::invalid_state:
            case http2_stream_data_write_status::content_length_exceeded:
                co_return std::make_error_code(std::errc::protocol_error);
        }
        co_return std::make_error_code(std::errc::protocol_error);
    }

    // Malformed received data is a stream error of type PROTOCOL_ERROR
    // (RFC 9113 section 8.1.1); any other abort cancels the stream.
    void abort(bool malformed = false) noexcept {
        if (aborted_) {
            return;
        }
        aborted_ = true;
        engine_.reset_stream_no_throw(stream_id_, malformed ? http2_error_code::protocol_error : http2_error_code::cancel);
        signal_.wake();
    }

private:
    friend class multiplexed_tunnel_transport_base<http2_sans_io_tunnel_transport>;

    void require_live() const {
        if (aborted_ || signal_.terminated()) {
            throw inbound_transport_error(aborted_ ? std::make_error_code(std::errc::operation_canceled) : signal_.terminal_error(), "HTTP/2 tunnel read");
        }
        if (signal_.stopped() || (!body_queue_.ended() && connection_.stream_receive_status(stream_id_) == http2_stream_receive_status::closed)) {
            throw inbound_transport_error(std::make_error_code(std::errc::connection_reset), "HTTP/2 tunnel read");
        }
    }

    template <typename buffer_type>
    [[nodiscard]] bool consume_tunnel_chunk(buffer_type& buffer, inbound_buffer_reservation* reservation) {
        const auto chunk = body_queue_.pop();
        // pop() returns the previous chunk's receive-window credit; flush
        // the WINDOW_UPDATE even if this reader suspends below.
        if (connection_.wants_write()) {
            wake_writer();
        }
        if (chunk.empty()) {
            return false;
        }
        if (reservation != nullptr) {
            inbound_append(buffer, *reservation, std::string_view(chunk.data(), chunk.size()));
        } else {
            buffer.append(std::string_view(chunk.data(), chunk.size()));
        }
        (void)body_queue_.release_active();
        if (connection_.wants_write()) {
            wake_writer();
        }
        return true;
    }

    [[nodiscard]] bool receive_ended() const noexcept {
        return body_queue_.ended();
    }

    void wake_writer() noexcept {
        write_signal_.notify();
    }

    http2_sans_io_session_engine& engine_;
    ruvia::http2_connection& connection_;
    http_stream_id stream_id_;
    multiplexed_request_body_queue& body_queue_;
    worker_signal& write_signal_;
    http2_data_output_budget& output_budget_;
    bool aborted_{false};
};
struct response_output_target final {
    ::ruvia::http2_connection& connection_;
    worker_signal& writer_;
    http_stream_id stream_id_;
};

struct push_target final {
    http2_sans_io_session_engine& owner_;
    http_stream_id stream_id_;
};

[[nodiscard]] http2_sans_io_stream_runtime* http2_select_stream_route(const route_table& routes_value, bool request_stream, const http2_server_request_view& request, http2_sans_io_stream_runtime_table& stream_runtimes, http_stream_id stream_id) {
    auto& runtime = stream_runtimes.ensure_accepted(stream_id);
    auto [resolution, body_mode] = resolve_multiplexed_stream_route(routes_value, request_stream, request.method_, request.path_, request.authority_, request.protocol_);
    return runtime.select_route(std::move(resolution), body_mode) ? &runtime : nullptr;
}

}  // namespace
http2_sans_io_session_engine::http2_sans_io_session_engine(asio::any_io_executor executor, asio::ip::tcp::socket& socket, const route_table& routes_value, http2_sans_io_session_context session_value) :
    executor_(std::move(executor)),
    socket_(socket),
    routes_(routes_value),
    session_(std::move(session_value)),
    inbound_buffers_(*session_.options().inbound_budget_, session_.options().server_.max_inbound_buffer_bytes_per_connection_),
    base_services_(session_.services().with_inbound_buffers(inbound_buffers_)),
    remote_address_(session_.services().remote_address()),
    connection_(ruvia::http2_connection::server({.frame_observer_ = session_.options().http2_frame_ ? +[](void* target, const http2_frame_metadata& metadata) noexcept {
                                                     auto& self = *static_cast<http2_sans_io_session_engine*>(target);
                                                     self.session_.options().http2_frame_(server_observation_access::http2_frame(self.base_services_.get_connection_info().connection_id(), metadata));
                                                 } : nullptr, .header_observer_ = session_.options().http2_headers_ ? +[](void* target, const http2_header_metadata& metadata) noexcept {
                                                     auto& self = *static_cast<http2_sans_io_session_engine*>(target);
                                                     self.session_.options().http2_headers_(server_observation_access::http2_headers(self.base_services_.get_connection_info().connection_id(), metadata));
                                                 } : nullptr, .observer_context_ = this, .request_target_policy_ = session_.options().server_.request_target_policy_})),
    write_signal_(session_.services().worker()),
    output_budget_(session_.services().worker()),
    handler_finished_(session_.services().worker()),
    writer_finished_(session_.services().worker()),
    admission_policy_(http_request_admission_policy::server(session_.options())),
    stream_runtimes_(termination_, &inbound_buffers_),
    buffered_response_writer_(*this, connection_, stream_runtimes_, write_signal_, output_budget_, response_file_io{.worker_ = session_.services().worker(), .stop_ = session_.services().get_stop_token(), .timeout_ = session_.options().server_.write_timeout_}) {
    // A plaintext handoff reuses the HTTP/1 scanner entry. It now tracks a
    // multiplexed session, not an unadmitted HTTP/1 request-head read.
    base_services_.bind_routes(routes_);
    session_.scanner_entry().bind_lifecycle(base_services_.connection_lifecycle_value());
    set_inactivity_phase();
    session_.scanner_entry().register_periodic_check(scanner_checks_, this, [](void* target, std::int64_t now_ms) noexcept {
        static_cast<http2_sans_io_session_engine*>(target)->expire_stream_deadlines(now_ms);
    }, [](void* target) noexcept {
        static_cast<http2_sans_io_session_engine*>(target)->request_drain();
    });
}

bool http2_sans_io_session_engine::wants_write() const noexcept {
    return connection_.wants_write();
}

void http2_sans_io_session_engine::take_output(std::string& output) {
    // Preserve assign() semantics when the caller reuses its scratch string. The
    // core batch operation only consumes output and invokes its observer after the
    // copy succeeds, so allocation failure leaves protocol bytes and budget intact.
    output.clear();
    (void)connection_.drain_output_batch(http2_data_output_credit_slots * http2_data_output_credit_bytes + 4096, output, [](void* context_value, http_stream_id stream_id, std::size_t payload_bytes) noexcept {
        static_cast<http2_data_output_budget*>(context_value)->note_data_output(stream_id, payload_bytes);
    }, &output_budget_);
    output_write_in_flight_ = !output.empty();
}

bool http2_sans_io_session_engine::write_failed() const noexcept {
    return lifecycle_.write_failed();
}

bool http2_sans_io_session_engine::writer_should_exit() const noexcept {
    return lifecycle_.stopping() && active_handler_tasks_ == 0;
}

worker_signal::wait_operation http2_sans_io_session_engine::wait_for_write() {
    return write_signal_.wait();
}

void http2_sans_io_session_engine::output_write_completed() noexcept {
    output_write_in_flight_ = false;
    finish_drain_if_ready();
    output_budget_.reconcile(connection_, true);
}

void http2_sans_io_session_engine::writer_write_failed(std::error_code error) noexcept {
    lifecycle_.mark_write_failed();
    terminate(error);
}

void http2_sans_io_session_engine::writer_submitting() noexcept {
    lifecycle_.mark_writer_submitted();
}

void http2_sans_io_session_engine::writer_launch_failed() noexcept {
    lifecycle_.mark_writer_launch_failed();
}

void http2_sans_io_session_engine::writer_completed(std::exception_ptr exception) noexcept {
    if (exception != nullptr) {
        lifecycle_.record_writer_failure(std::move(exception));
        terminate(std::make_error_code(std::errc::operation_canceled));
    }
    lifecycle_.mark_writer_done();
    writer_finished_.notify();
}

bool http2_sans_io_session_engine::connection_failed() const noexcept {
    return connection_.connection_error().has_value();
}

bool http2_sans_io_session_engine::terminated() const noexcept {
    return termination_.terminated();
}

bool http2_sans_io_session_engine::drain_finished() const noexcept {
    return drain_finished_;
}

void http2_sans_io_session_engine::request_drain() noexcept {
    // The scanner asks for a drain only when a connection timeout fired; it
    // recorded the close request before invoking this callback.
    drain_timer_.request_timeout_drain([this]() noexcept {
        begin_drain();
    }, [this]() noexcept {
        finish_drain_if_ready();
    });
}

void http2_sans_io_session_engine::begin_drain() noexcept {
    try {
        // closed: the connection already failed and its termination path runs.
        (void)connection_.begin_drain();
    } catch (const std::bad_alloc&) {
        session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
        terminate(std::make_error_code(std::errc::not_enough_memory));
        return;
    } catch (...) {
        session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
        terminate(std::make_error_code(std::errc::io_error));
        return;
    }
    wake_writer();
    arm_drain_timer();
}

void http2_sans_io_session_engine::arm_drain_timer() noexcept {
    // RFC 9113 §6.8 asks only for "at least one round-trip time" before the
    // final GOAWAY; nothing requires waiting for the PING ACK.
    drain_timer_.arm_if_needed(session_.services().worker(), termination_.terminated(), connection_.drain_final(), multiplexed_drain_round_trip_bound, [this]() noexcept {
        drain_timer_expired();
    }, [this]() noexcept {
        terminate(std::make_error_code(std::errc::not_enough_memory));
    });
}

void http2_sans_io_session_engine::drain_timer_expired() noexcept {
    drain_timer_.finish_expired_drain(true, termination_.terminated(), [this]() noexcept {
        try {
            // closed: the connection already failed and its termination path runs.
            (void)connection_.finish_drain();
            return true;
        } catch (const std::bad_alloc&) {
            session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
            terminate(std::make_error_code(std::errc::not_enough_memory));
            return false;
        } catch (...) {
            session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
            terminate(std::make_error_code(std::errc::io_error));
            return false;
        }
    }, [this]() noexcept {
        wake_writer();
    }, [this]() noexcept {
        finish_drain_if_ready();
    });
}

void http2_sans_io_session_engine::finish_drain_if_ready() noexcept {
    // The first GOAWAY of a server drain still admits in-flight streams; only the
    // final one (after the round trip or its time bound) lets the connection close.
    // A write in flight still owns the socket; its completion re-checks.
    drain_timer_.finish_if_ready(!drain_finished_ && connection_.drain_final() && !output_write_in_flight_, stream_runtimes_.size() == 0 && active_handler_tasks_ == 0 && !connection_.wants_write(), [this]() noexcept {
        drain_finished_ = true;
        std::error_code error;
        socket_.cancel(error);
    }, [this]() noexcept {
        // A connection timeout's drain reached its bound with the write side
        // idle: cancel the remaining streams and end the session now. The
        // writer still flushes the final GOAWAY before the close alert.
        drain_finished_ = true;
        terminate(std::make_error_code(std::errc::timed_out));
    });
}

void http2_sans_io_session_engine::peer_input_ended() noexcept {
    base_services_.set_connection_close_reason(connection_close_reason::peer_eof);
    // RFC 9113 §6.8: "Endpoints SHOULD always send a GOAWAY frame before
    // closing a connection". The session closes either way; a failed
    // allocation only loses this frame.
    try {
        // closed: the connection already failed and its termination path runs.
        (void)connection_.finish_drain();
    } catch (...) {
        session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
        return;
    }
    wake_writer();
}

void http2_sans_io_session_engine::set_inactivity_phase() noexcept {
    const auto next_phase = multiplexed_inactivity_phase(connection_.peer_settings().has_value(), connection_.header_block_in_progress(), stream_runtimes_.size() != 0 || active_handler_tasks_ != 0, stream_runtimes_.tunnel_count() != 0);
    if (inactivity_phase_ == next_phase) {
        return;
    }
    inactivity_phase_ = next_phase;
    session_.scanner_entry().set_phase(next_phase);
}

void http2_sans_io_session_engine::expire_stream_deadlines(std::int64_t now_ms) noexcept {
    const auto& server = session_.options().server_;
    // Resetting a stream can remove its runtime, so each pass resets at most
    // one stream, outside the table walk. Each expiry is one-shot (the body is
    // marked closed, a send-window wait expires once), so the passes end.
    while (!termination_.terminated()) {
        http_stream_id overdue_stream = 0;
        auto expiry = multiplexed_stream_deadline_expiry::none;
        stream_runtimes_.for_each([&](http2_sans_io_stream_runtime& runtime) {
            if (overdue_stream != 0) {
                return;
            }
            expiry = check_multiplexed_stream_deadlines(runtime, now_ms, server);
            if (expiry != multiplexed_stream_deadline_expiry::none) {
                overdue_stream = runtime.stream_id();
            }
        });
        if (overdue_stream == 0) {
            return;
        }
        if (expiry == multiplexed_stream_deadline_expiry::request_body) {
            stream_runtimes_.mark_request_body_closed(overdue_stream);
        }
        // Only this stream ends, without a response, where HTTP/1 closes its
        // connection for the same timeout.
        reset_event_stream(overdue_stream, http2_error_code::cancel);
    }
}

void http2_sans_io_session_engine::remove_stream_runtime(http_stream_id stream_id) noexcept {
    if (stream_runtimes_.remove(stream_id)) {
        set_inactivity_phase();
    }
}

http2_feed_status http2_sans_io_session_engine::feed_read(std::string_view bytes_value) {
    const bool initial = !connection_.peer_settings().has_value() || connection_.header_block_in_progress();
    const auto progress = connection_.received_stream_progress();
    const auto result_value = feed_and_drain(bytes_value);
    if (initial || connection_.received_stream_progress() != progress) {
        session_.scanner_entry().touch();
    }
    return result_value;
}

void http2_sans_io_session_engine::wake_writer() noexcept {
    if (connection_.wants_write() || writer_should_exit()) {
        write_signal_.notify();
    }
}

void http2_sans_io_session_engine::terminate(std::error_code error) noexcept {
    if (!termination_.terminate(error)) {
        return;
    }
    if (auto* lifecycle = base_services_.connection_lifecycle_value(); lifecycle != nullptr && (!drain_finished_ || error == std::errc::timed_out)) {
        lifecycle->note_error(error);
    }
    output_budget_.wake();
    std::error_code ignored;
    socket_.cancel(ignored);
    stream_runtimes_.for_each([](http2_sans_io_stream_runtime& runtime) {
        if (auto* signal = runtime.signal()) {
            signal->stop();
        }
    });
    write_signal_.notify();
}

void http2_sans_io_session_engine::reset_stream_no_throw(http_stream_id stream_id, http2_error_code error) noexcept {
    try {
        (void)connection_.submit_reset(stream_id, error);
        if (auto* signal = stream_runtimes_.signal_for(stream_id)) {
            signal->stop();
        }
    } catch (const std::bad_alloc&) {
        session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
        terminate(std::make_error_code(std::errc::not_enough_memory));
    } catch (...) {
        session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
        terminate(std::make_error_code(std::errc::io_error));
    }
    output_budget_.release_and_reconcile(stream_id, connection_);
    output_budget_.wake();
    wake_writer();
}

bool http2_sans_io_session_engine::push_request(http_stream_id associated_stream_id, http_request_head_view request) {
    auto* parent_value = stream_runtimes_.find(associated_stream_id);
    const auto* head = parent_value != nullptr ? parent_value->request_head() : nullptr;
    if (head == nullptr || (associated_stream_id & 1U) == 0) {
        return false;
    }
    const auto original = head->request_view();
    if (!http_ascii_equals_ignore_case(original.scheme_, request.scheme_) || !http_authorities_equal(borrowed_text(original.authority_), request.authority_.value_or(borrowed_text()), http_ascii_equals_ignore_case(original.scheme_, "https") ? 443 : 80)) {
        throw std::invalid_argument("push request must use its associated request origin");
    }
    auto promised = connection_.submit_push_request(associated_stream_id, request);
    if (!promised) {
        if (promised.error() == http2_push_submit_error::invalid_request) {
            throw std::invalid_argument("invalid HTTP/2 push request");
        }
        return false;
    }
    auto& promised_event = *promised;
    const auto id = promised_event.stream_id();
    http2_sans_io_stream_runtime* runtime = nullptr;
    try {
        runtime = http2_select_stream_route(routes_, static_cast<bool>(base_services_.request_stream()), promised_event.request_view(), stream_runtimes_, id);
        if (runtime == nullptr || !runtime->hold_request_head(std::move(promised_event))) {
            throw std::logic_error("HTTP/2 push dispatch admission failed");
        }
    } catch (...) {
        reset_stream_no_throw(id, http2_error_code::cancel);
        remove_stream_runtime(id);
        throw;
    }
    runtime->bind_push_parent(associated_stream_id);
    has_pushed_streams_ = true;
    if (!admit_stream(id)) {
        reset_event_stream(id, http2_error_code::cancel);
        return false;
    }
    wake_writer();
    return true;
}

task<void> http2_sans_io_session_engine::dispatch_one(http_stream_id stream_id) {
    struct stream_cleanup_guard final {
        http2_sans_io_session_engine& engine_;
        http_stream_id stream_id_;
        ~stream_cleanup_guard() noexcept {
            if (auto* runtime = engine_.stream_runtimes_.find(stream_id_)) {
                runtime->discard_body();
                if (!engine_.connection_.stream_aborted(stream_id_)) {
                    // RFC 9113 §8.1: once the response sent END_STREAM, a still-open
                    // request half is closed with NO_ERROR; an unfinished stream is
                    // cancelled.
                    engine_.reset_stream_no_throw(stream_id_, runtime->response_ended() ? http2_error_code::no_error : http2_error_code::cancel);
                }
            }
            engine_.output_budget_.release_and_reconcile(stream_id_, engine_.connection_);
            engine_.remove_stream_runtime(stream_id_);
            engine_.wake_writer();
        }
    } cleanup{*this, stream_id};
    try {
        const auto& options = session_.options();
        const auto request_start = options.access_log_.callback_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        co_await multiplexed_dispatch_turn(session_.services().worker());
        auto* stream_runtime = stream_runtimes_.find(stream_id);
        auto* request_head = stream_runtime != nullptr ? stream_runtime->request_head() : nullptr;
        if (request_head == nullptr) {
            co_return;
        }
        if (!stream_runtime->route_selected()) {
            reset_stream_no_throw(stream_id, http2_error_code::internal_error);
            co_return;
        }
        const bool streaming_body = stream_runtime->body_mode() == request_body_mode::stream;
        auto* stream_signal = stream_runtime->signal();
        if (stream_signal == nullptr) {
            reset_stream_no_throw(stream_id, http2_error_code::internal_error);
            co_return;
        }
        http_request request = request_head->build_request(streaming_body ? std::string_view{} : stream_runtime->buffered_body());
        response_output_target output_target{connection_, write_signal_, stream_id};
        http_interim_response_output interim_output(&output_target, [](void* raw, const http_interim_response_head& head) {
            auto& target = *static_cast<response_output_target*>(raw);
            const auto status = target.connection_.submit_interim_response_head(target.stream_id_, head);
            if (status != http_submit_status::accepted) {
                throw std::invalid_argument("HTTP/2 interim response rejected");
            }
            target.writer_.notify();
        });
        http_connection_advertisement_output advertisements(&output_target, [](void* raw, std::span<const std::string_view> origins) {
            auto& target = *static_cast<response_output_target*>(raw);
            if (target.connection_.submit_origin_advertisement(origins) != http_submit_status::accepted) {
                throw std::invalid_argument("HTTP/2 ORIGIN advertisement rejected");
            }
            target.writer_.notify();
        }, [](void* raw, std::string_view value) {
            auto& target = *static_cast<response_output_target*>(raw);
            if (target.connection_.submit_alternative_service_advertisement(target.stream_id_, {}, value) != http_submit_status::accepted) {
                throw std::invalid_argument("HTTP/2 ALTSVC advertisement rejected");
            }
            target.writer_.notify();
        });
        push_target push_target_value{*this, stream_id};
        http_push_output push_output(&push_target_value, [](void* raw, http_request_head_view promised_request) -> bool {
            auto& target = *static_cast<push_target*>(raw);
            return target.owner_.push_request(target.stream_id_, promised_request);
        });
        const auto expectation_plan = request_head->expectation_plan(http_unsupported_expectation_policy::reject);
        auto admission_services = base_services_;
        const auto& initial = request_head->snapshot();
        admission_services.bind_body_state({
            .framing_ = initial.body_open_ ? request_body_framing::multiplexed : request_body_framing::none,
            .content_length_ = initial.declared_content_length_,
            .initial_end_stream_ = (stream_id & 1U) != 0 ? std::optional(initial.initial_end_stream_) : std::nullopt,
        });
        auto reset_request = [this, stream_id](request_reset_code error) {
            const auto* code = std::get_if<http2_error_code>(&error);
            reset_stream_no_throw(stream_id, code != nullptr ? *code : http2_error_code::cancel);
        };
        request_stream_control stream_control{function_ref<void(request_reset_code)>(reset_request)};
        admission_services.bind_stream_control(stream_control);
        admission_services.bind_request_channels({
            .interim_output_ = &interim_output,
            .connection_advertisements_ = &advertisements,
            .push_output_ = &push_output,
            .priority_update_ = &stream_runtime->priority(),
        });
        admission_services.bind_request_trailers(stream_runtime->trailers(), &stream_runtime->trailers_published());

        struct dispatch_adapter final {
            using body_reader_type = http2_sans_io_request_body_reader;
            using response_sink_type = http2_sans_io_response_stream_sink;
            using tunnel_transport_type = http2_sans_io_tunnel_transport;

            http2_sans_io_session_engine& engine_;
            http_stream_id stream_id_;
            http2_sans_io_stream_runtime& runtime_;
            multiplexed_stream_signal& signal_;
            bool streaming_body_;
            bool connect_pending_;

            [[nodiscard]] http_stream_id stream_id() const noexcept {
                return stream_id_;
            }
            [[nodiscard]] http2_buffered_response_writer& writer() const noexcept {
                return engine_.buffered_response_writer_;
            }
            void emplace_body_reader(std::optional<body_reader_binding<body_reader_type>>& storage, http_interim_response_output* continue_output) const {
                storage.emplace(engine_.connection_, stream_id_, runtime_, signal_, engine_.write_signal_, continue_output);
            }
            void emplace_response_sink(std::optional<response_sink_type>& storage, http_known_method method, worker_codecs& codecs, http_response_coding_selection coding, const compression_config* compression, const http_cors_policy* cors) const {
                storage.emplace(engine_.connection_, stream_id_, runtime_, engine_.write_signal_, signal_, engine_.output_budget_, method, codecs, coding, compression, cors);
            }
            void reset_stream(bool cancelled) const noexcept {
                engine_.reset_stream_no_throw(stream_id_, cancelled ? http2_error_code::cancel : http2_error_code::internal_error);
            }
            [[nodiscard]] bool stream_aborted() const noexcept {
                return engine_.connection_.stream_aborted(stream_id_);
            }
            [[nodiscard]] bool reject_replay_unsafe_early_request(http_response&, http_response_tail&) const noexcept {
                return false;
            }
            [[nodiscard]] bool can_accept_tunnel() const noexcept {
                return streaming_body_ && connect_pending_;
            }
            [[nodiscard]] bool can_accept_websocket() const noexcept {
                return streaming_body_;
            }
            void submit_connect_head(const http_response& head_response) const {
                if (engine_.connection_.submit_connect_response_head(stream_id_, head_response) != http_submit_status::accepted || !engine_.stream_runtimes_.mark_tunnel(stream_id_)) {
                    throw std::invalid_argument("HTTP/2 CONNECT response head rejected");
                }
            }
            [[nodiscard]] auto validate_websocket(const http_request& req, websocket_handshake_validation_options opts) const {
                return engine_.connection_.validate_websocket_handshake(stream_id_, req, opts);
            }
            [[nodiscard]] websocket_extended_connect_negotiation submit_websocket(const http_request& req, const websocket_handshake_validation_result& validation, websocket_server_handshake_options opts) const {
                const auto result = engine_.connection_.submit_websocket_handshake(stream_id_, req, validation, opts);
                if (!result || !engine_.stream_runtimes_.mark_tunnel(stream_id_)) {
                    throw std::invalid_argument("HTTP/2 WebSocket handshake rejected");
                }
                return *result;
            }
            [[nodiscard]] tunnel_transport_type finish_upgrade_commit(http_status_code status, context& context_value, http_response_tail& tail) const {
                runtime_.mark_response_committed();
                engine_.set_inactivity_phase();
                context_access::commit_upgrade(context_value);
                engine_.wake_writer();
                tail.record_access(engine_.session_.options().access_log_, status);
                return tunnel_transport_type(engine_, engine_.connection_, stream_id_, runtime_.body_queue(), signal_, engine_.write_signal_, engine_.output_budget_);
            }
            void prepare_response_stream_dispatch() const noexcept {
                if (engine_.connection_.stream_aborted(stream_id_)) {
                    signal_.stop();
                }
            }
        };

        co_await dispatch_multiplexed_request_stream(
            dispatch_adapter{
                .engine_ = *this,
                .stream_id_ = stream_id,
                .runtime_ = *stream_runtime,
                .signal_ = *stream_signal,
                .streaming_body_ = streaming_body,
                .connect_pending_ = initial.connect_pending_,
            },
            *stream_runtime, *stream_signal, request, expectation_plan, request_start, initial.connect_pending_, admission_policy_, admission_services, interim_output, routes_, options, session_.scanner_entry(), inbound_buffers_, remote_address_);
    } catch (...) {
        const auto failure = std::current_exception();
        if (!connection_.stream_aborted(stream_id)) {
            reset_stream_no_throw(stream_id, http2_error_code::internal_error);
        }
        session_.options().connection_failure_.invoke(remote_address_, failure);
    }
}

bool http2_sans_io_session_engine::admit_stream(http_stream_id stream_id) {
    bool counted = false;
    try {
        auto* signal = stream_runtimes_.begin_dispatch(stream_id, session_.services().worker());
        if (signal == nullptr) {
            return false;
        }
        ++active_handler_tasks_;
        counted = true;
        ruvia::async_start(dispatch_one(stream_id), asio::bind_executor(executor_, [this](std::exception_ptr exception) noexcept {
            if (exception != nullptr) {
                // dispatch_one() contains its failures, so this is a broken invariant: the session's stream state is no longer trusted and the session ends. HTTP/3 keeps its connection, restoring the one stream outside the coroutine.
                if (auto* lifecycle = base_services_.connection_lifecycle_value()) {
                    lifecycle->note_exception(exception);
                }
                session_.options().connection_failure_.invoke(remote_address_, std::move(exception));
                terminate(std::make_error_code(std::errc::operation_canceled));
            }
            --active_handler_tasks_;
            set_inactivity_phase();
            finish_drain_if_ready();
            if (active_handler_tasks_ == 0) {
                handler_finished_.notify();
            }
            wake_writer();
        }));
    } catch (...) {
        if (counted) {
            --active_handler_tasks_;
        }
        if (auto* runtime = stream_runtimes_.find(stream_id)) {
            runtime->discard_body();
        }
        session_.options().connection_failure_.invoke(remote_address_, std::current_exception());
        return false;
    }
    return true;
}

void http2_sans_io_session_engine::reset_event_stream(http_stream_id stream_id, http2_error_code error) noexcept {
    auto* signal = stream_runtimes_.signal_for(stream_id);
    reset_stream_no_throw(stream_id, error);
    if (signal != nullptr) {
        signal->wake();
    } else {
        remove_stream_runtime(stream_id);
    }
    wake_writer();
}

http2_sans_io_stream_runtime* http2_sans_io_session_engine::resolve_stream_route(const http2_request_head_event& message_head) {
    const auto request_view = message_head.request_view();
    if (request_view.method_.empty()) {
        return nullptr;
    }
    return http2_select_stream_route(routes_, static_cast<bool>(base_services_.request_stream()), request_view, stream_runtimes_, message_head.stream_id());
}

void http2_sans_io_session_engine::on_message_head(http2_request_head_event& message_head) {
    const auto& options = session_.options();
    const auto stream_id = message_head.stream_id();
    base_services_.note_connection_request();
    ++accepted_request_heads_;
    if (!connection_.draining() && options.server_.max_requests_per_connection_.has_value() && accepted_request_heads_ >= *options.server_.max_requests_per_connection_) {
        begin_drain();
    }
    const auto expectation_plan = message_head.expectation_plan(http_unsupported_expectation_policy::reject);
    const auto snapshot = message_head.snapshot();
    auto* stream_runtime = resolve_stream_route(message_head);
    if (stream_runtime == nullptr || !stream_runtime->hold_request_head(std::move(message_head))) {
        reset_event_stream(stream_id, http2_error_code::internal_error);
        return;
    }
    // An accepted stream ends the stream-less idle wait (awaiting_stream),
    // even when it starts and ends within this input batch.
    set_inactivity_phase();
    if (snapshot.priority_update_.has_value()) {
        stream_runtime->set_priority(snapshot.priority_update_->request_priority());
    }
    const bool connect_request = snapshot.connect_pending_;
    if (snapshot.body_open_ && !connect_request) {
        stream_runtimes_.mark_request_body_open(stream_id, session_.scanner_entry().last_active_ms());
    }
    const bool resolved_route = !connect_request && stream_runtime->route_selected() && stream_runtime->resolution().resolved() != nullptr;
    // A request that ended with its head is dispatched at its END_STREAM
    // event (on_message_end), never from its head.
    const auto plan = plan_multiplexed_request_head(*stream_runtime, admission_policy_, expectation_plan, resolved_route, snapshot.declared_content_length_, snapshot.body_open_, false);
    if (plan.send_continue_) {
        const auto status = connection_.submit_interim_response_head(stream_id, http_interim_response_head(ruvia::http_status::continue_));
        if (status == http_submit_status::accepted) {
            wake_writer();
        } else {
            if (status != http_submit_status::closed) {
                reset_event_stream(stream_id, http2_error_code::internal_error);
            } else {
                remove_stream_runtime(stream_id);
            }
            return;
        }
    }
    if (plan.admit_ && !admit_stream(stream_id)) {
        reset_event_stream(stream_id, http2_error_code::internal_error);
    }
}

void http2_sans_io_session_engine::on_body_chunk(http_stream_data_event& body_chunk) {
    const auto& options = session_.options();
    const auto stream_id = body_chunk.stream_id();
    auto* stream_runtime = stream_runtimes_.find(stream_id);
    if (stream_runtime == nullptr) {
        // Destroying the taken credit returns its bytes to the receive windows.
        if (std::move(body_chunk).take_credit().valid()) {
            wake_writer();
        }
        return;
    }
    // The reader stamped its scanner entry when this input arrived.
    stream_runtime->note_request_body_progress(session_.scanner_entry().last_active_ms());
    if (!stream_runtime->route_selected()) {
        reset_event_stream(stream_id, http2_error_code::internal_error);
        return;
    }
    const bool streaming_body = stream_runtime->body_mode() == request_body_mode::stream;
    if (stream_runtime->body_failure().has_value() || (!streaming_body && stream_runtime->dispatched())) {
        // A buffered body is dispatched before its end only when its
        // expectation was rejected, its body limit was exceeded, or its route
        // is unresolved: the handler never receives that content and the
        // request borrows the buffered bytes as they were at dispatch.
        // Appending would reallocate under that borrowed view, so later DATA
        // is discarded and only its flow-control credit returned.
        (void)std::move(body_chunk).take_credit();
        wake_writer();
        return;
    }
    if (streaming_body && !stream_runtime->dispatched()) {
        // A streamed body is dispatched from its request head.
        reset_event_stream(stream_id, http2_error_code::internal_error);
        return;
    }
    store_multiplexed_request_body_chunk(*stream_runtime, body_chunk.bytes(), std::move(body_chunk).take_credit(), http_request_body_limit(stream_runtime->resolution(), stream_runtime->body_mode(), admission_policy_), options.server_.max_buffered_body_bytes_, [this, stream_id](bool cancelled) noexcept {
        reset_event_stream(stream_id, cancelled ? http2_error_code::cancel : http2_error_code::internal_error);
    }, [this]() noexcept {
        wake_writer();
    }, [this, stream_id] {
        return admit_stream(stream_id);
    });
}

void http2_sans_io_session_engine::on_tunnel_data(http_stream_data_event& tunnel_data) {
    const auto& options = session_.options();
    const auto stream_id = tunnel_data.stream_id();
    auto* stream_runtime = stream_runtimes_.find(stream_id);
    auto* signal = stream_runtime != nullptr ? stream_runtime->signal() : nullptr;
    if (stream_runtime == nullptr || signal == nullptr) {
        if (std::move(tunnel_data).take_credit().valid()) {
            wake_writer();
        }
        return;
    }
    if (!stream_runtime->route_selected() || stream_runtime->body_mode() != request_body_mode::stream) {
        // Only a CONNECT that no tunnel route will accept lacks a streaming body:
        // its optimistic DATA is never consumed, so return the credit at once.
        (void)std::move(tunnel_data).take_credit();
        wake_writer();
        return;
    }
    store_multiplexed_tunnel_bytes(*stream_runtime, tunnel_data.bytes(), std::move(tunnel_data).take_credit(), options.server_.max_buffered_body_bytes_, [this, stream_id]() noexcept {
        reset_event_stream(stream_id, http2_error_code::cancel);
    });
}

void http2_sans_io_session_engine::on_tunnel_end(const http2_tunnel_end_event& tunnel_end) noexcept {
    if (auto* stream_runtime = stream_runtimes_.find(tunnel_end.stream_id())) {
        stream_runtime->body_queue().mark_ended();
        if (auto* signal = stream_runtime->signal()) {
            signal->wake();
        }
    }
}

void http2_sans_io_session_engine::on_message_end(http_stream_message_end_event& message_end) {
    const auto stream_id = message_end.stream_id();
    auto* stream_runtime = stream_runtimes_.find(stream_id);
    if (stream_runtime == nullptr) {
        if (!connection_.stream_aborted(stream_id)) {
            reset_event_stream(stream_id, http2_error_code::internal_error);
        }
        return;
    }
    stream_runtimes_.mark_request_body_closed(stream_id);
    if (stream_runtime->trailers().append_received(std::move(message_end).take_trailers()) != http_request_trailer_status::accepted) {
        throw std::logic_error("HTTP/2 decoder published invalid request trailers");
    }
    if (stream_runtime->route_selected() && stream_runtime->body_mode() == request_body_mode::stream) {
        // Before admission: the handler may start inline and read at once.
        stream_runtime->body_queue().mark_ended();
    }
    if (auto* signal = stream_runtime->signal()) {
        signal->wake();
    } else {
        if (stream_runtime->body_mode() == request_body_mode::buffered && !stream_runtime->body_failure().has_value()) {
            stream_runtime->publish_trailers();
        }
        if (!admit_stream(stream_id)) {
            reset_event_stream(stream_id, http2_error_code::internal_error);
        }
    }
}

void http2_sans_io_session_engine::on_stream_closed(const http_stream_closed_event& stream_closed) noexcept {
    const auto stream_id = stream_closed.stream_id();
    if (has_pushed_streams_) {
        stream_runtimes_.for_each([this, stream_id](http2_sans_io_stream_runtime& child_value) {
            if (child_value.push_parent() == stream_id) {
                reset_stream_no_throw(child_value.stream_id(), http2_error_code::cancel);
                if (auto* child_signal = child_value.signal()) {
                    child_signal->wake();
                }
            }
        });
    }
    output_budget_.release_and_reconcile(stream_id, connection_);
    auto* stream_runtime = stream_runtimes_.find(stream_id);
    auto* signal = stream_runtime != nullptr ? stream_runtime->signal() : nullptr;
    if (signal != nullptr) {
        if (connection_.stream_aborted(stream_id)) {
            output_budget_.wake();
            signal->stop();
        } else {
            signal->wake();
        }
    } else {
        remove_stream_runtime(stream_id);
    }
}

void http2_sans_io_session_engine::drain_events() {
    for (;;) {
        auto event = connection_.next_event();
        if (!event.has_value()) {
            break;
        }
        if (auto* request_head = event->request_head()) {
            on_message_head(*request_head);
        } else if (auto* data = event->data()) {
            if (data->kind() == http_stream_data_kind::tunnel) {
                on_tunnel_data(*data);
            } else {
                on_body_chunk(*data);
            }
        } else if (const auto* tunnel_end = event->tunnel_end()) {
            on_tunnel_end(*tunnel_end);
        } else if (auto* message_end = event->message_end()) {
            on_message_end(*message_end);
        } else if (const auto* stream_closed = event->stream_closed()) {
            on_stream_closed(*stream_closed);
        } else if (const auto* update = event->priority_update(); update != nullptr) {
            if (auto* runtime = stream_runtimes_.find(update->element_id_)) {
                runtime->set_priority(update->fields_.request_priority());
            }
        }
    }
    // SETTINGS and WINDOW_UPDATE can restore DATA capacity without publishing
    // an application event; producers must retry their caller-owned suffixes.
    stream_runtimes_.for_each([](http2_sans_io_stream_runtime& runtime) {
        runtime.wake_output_waiter();
    });
}

http2_feed_status http2_sans_io_session_engine::feed_and_drain(std::string_view bytes_value) {
    // Once per read, outside the retry loop below, which feeds the same bytes again.
    if (const auto observer = session_.options().http2_input_) {
        observer(server_observation_access::http2_input(base_services_.get_connection_info().connection_id(), std::as_bytes(std::span(bytes_value.data(), bytes_value.size()))));
    }
    for (;;) {
        const auto result_value = connection_.feed(bytes_value);
        if (result_value == http2_feed_status::protocol_failure) {
            base_services_.set_connection_close_reason(connection_close_reason::protocol_error);
        }
        drain_events();
        if (result_value != http2_feed_status::events_pending) {
            return result_value;
        }
    }
}

task<void> http2_sans_io_session_engine::finish() {
    lifecycle_.begin_stopping();
    wake_writer();
    while (active_handler_tasks_ != 0) {
        co_await handler_finished_.wait();
    }
    wake_writer();
    while (lifecycle_.writer_join_pending()) {
        co_await writer_finished_.wait();
    }
    lifecycle_.rethrow_writer_failure();
}

namespace {

template <typename stream_type>
task<void> run_http2_sans_io_writer(stream_type& stream, http2_sans_io_session_engine& engine) {
    std::string write_scratch;
    for (;;) {
        while (engine.wants_write()) {
            engine.take_output(write_scratch);
            if (engine.write_failed()) {
                continue;
            }

            std::error_code write_error;
            {
                // The reader keeps the entry in its own phase (readiness,
                // awaiting a stream, active streams, or long_lived for an
                // RFC 8441 tunnel); this clock lets write_timeout close a peer
                // that stopped reading regardless. Every transfer renews it.
                const connection_scanner::entry::write_scope write_stall_clock(engine.scanner_entry());
                const auto write_result = co_await connection_gather_write(stream, std::array<asio::const_buffer, 1>{asio::buffer(write_scratch)});
                write_error = write_result.error_;
            }
            if (write_error) {
                engine.writer_write_failed(write_error);
                continue;
            }
            engine.output_write_completed();
            // Leave room for the frame header and string capacity growth, but keep retention bounded.
            http_clear_string_retaining_small(write_scratch, http2_data_output_credit_slots * http2_data_output_credit_bytes + 4096);
        }
        if (engine.writer_should_exit()) {
            co_return;
        }
        co_await engine.wait_for_write();
    }
}

template <typename stream_type>
task<http_connection_close> run_http2_sans_io_session_impl(stream_type& stream, asio::ip::tcp::socket& socket, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes) {
    auto executor = asio::any_io_executor(stream.get_executor());
    http2_sans_io_session_engine engine(executor, socket, routes_value, std::move(session_value));

    engine.writer_submitting();
    try {
        ruvia::async_start(run_http2_sans_io_writer(stream, engine), asio::bind_executor(executor, [&engine](std::exception_ptr exception) noexcept {
            engine.writer_completed(exception);
        }));
    } catch (...) {
        engine.writer_launch_failed();
        engine.terminate(std::make_error_code(std::errc::operation_canceled));
        throw;
    }

    std::error_code reader_terminal_error;
    std::exception_ptr reader_failure;
    try {
        engine.drain_events();
        if (!engine.connection_failed() && !initial_bytes.empty()) {
            (void)engine.feed_and_drain(initial_bytes);
        }
        engine.wake_writer();

        if (!engine.connection_failed() && !engine.terminated()) {
            std::array<char, 16384> read_buffer;
            for (;;) {
                engine.set_inactivity_phase();
                auto read_completion = co_await ruvia::async_asio<std::size_t>([&stream, &read_buffer](auto handler) mutable {
                    stream.async_read_some(asio::buffer(read_buffer), std::move(handler));
                });
                const auto error = read_completion.code();
                const auto bytes_read = read_completion.value();
                if (error || bytes_read == 0) {
                    reader_terminal_error = error ? error : std::make_error_code(std::errc::connection_reset);
                    if (reader_terminal_error == asio::error::eof) {
                        engine.peer_input_ended();
                    }
                    break;
                }
                const auto result_value = engine.feed_read(std::string_view(read_buffer.data(), bytes_read));
                engine.wake_writer();
                if (result_value == http2_feed_status::protocol_failure || engine.write_failed()) {
                    if (result_value == http2_feed_status::protocol_failure) {
                        reader_terminal_error = std::make_error_code(std::errc::protocol_error);
                    }
                    break;
                }
            }
        }
    } catch (...) {
        reader_failure = std::current_exception();
        reader_terminal_error = std::make_error_code(std::errc::operation_canceled);
    }

    if (!engine.terminated()) {
        if (!reader_terminal_error) {
            reader_terminal_error = engine.connection_failed() ? std::make_error_code(std::errc::protocol_error) : std::make_error_code(std::errc::connection_aborted);
        }
        engine.terminate(reader_terminal_error);
    }

    std::exception_ptr finish_failure;
    try {
        co_await engine.finish();
    } catch (...) {
        finish_failure = std::current_exception();
    }
    if (reader_failure != nullptr) {
        std::rethrow_exception(reader_failure);
    }
    if (finish_failure != nullptr) {
        std::rethrow_exception(finish_failure);
    }
    // A failed write leaves nothing to end gracefully. A clean peer end (FIN,
    // or TLS close_notify) earns this side's final GOAWAY and close alert. A
    // completed drain (request limit, or a timeout's drain at its
    // bound) or a connection error ended the session with GOAWAY while peer
    // frames may still arrive: close lingering (RFC 9113 §9.1, RFC 9112 §9.6).
    // Transport errors close at once, and so does a stopping worker, whatever
    // this mode.
    if (engine.write_failed()) {
        co_return http_connection_close::abort;
    }
    if (reader_terminal_error == asio::error::eof) {
        co_return http_connection_close::notify;
    }
    co_return engine.drain_finished() || engine.connection_failed() ? http_connection_close::linger : http_connection_close::abort;
}

}  // namespace

task<http_connection_close> run_http2_sans_io_session(inbound_socket_stream& stream, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes) {
    return run_http2_sans_io_session_impl(stream, stream.lowest_layer(), routes_value, std::move(session_value), initial_bytes);
}

task<http_connection_close> run_http2_sans_io_session(server_tls_stream& stream, const route_table& routes_value, http2_sans_io_session_context session_value, std::string_view initial_bytes) {
    return run_http2_sans_io_session_impl(stream, stream.lowest_layer(), routes_value, std::move(session_value), initial_bytes);
}

template <typename stream_type>
task<http_connection_close> worker_connections::run_http2(stream_type& stream, tcp_socket_type& socket, context_services services) {
    connection_scanner::entry scanner_entry;
    connection_scanner::guard scanner_guard(scanner_, scanner_entry, connection_transport::tcp(socket));
    co_return co_await run_http2_sans_io_session(stream, routes_, http2_sans_io_session_context(std::move(services), options_, scanner_entry));
}

template task<http_connection_close> worker_connections::run_http2<inbound_socket_stream>(inbound_socket_stream&, tcp_socket_type&, context_services);
template task<http_connection_close> worker_connections::run_http2<server_tls_stream>(server_tls_stream&, tcp_socket_type&, context_services);

namespace {

[[nodiscard]] http2_stream_data_write_status classify_aborted_write(const multiplexed_stream_signal* signal, const bool* aborted) noexcept {
    if (aborted != nullptr && *aborted) {
        return http2_stream_data_write_status::local_aborted;
    }
    if (signal != nullptr && signal->terminated()) {
        return http2_stream_data_write_status::session_terminated;
    }
    return http2_stream_data_write_status::peer_closed;
}

}  // namespace

task<bool> await_http2_send_window(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal* signal, const bool* aborted) {
    // Marks the whole wait, across wakes that find no capacity, so the
    // session's write_timeout check sees one continuous stall.
    std::optional<multiplexed_stream_signal::output_wait_guard> wait_guard;
    for (;;) {
        if ((aborted != nullptr && *aborted) || connection.stream_aborted(stream_id) || signal == nullptr || signal->terminated()) {
            co_return false;
        }
        const auto window = connection.send_window_state(stream_id);
        if (!window) {
            co_return false;
        }
        if (window->available_ != 0) {
            co_return true;
        }
        if (!wait_guard.has_value()) {
            wait_guard.emplace(*signal);
        }
        co_await signal->wait();
    }
}

http2_stream_data_submit_result submit_http2_stream_data_multi(ruvia::http2_connection& connection, http_stream_id stream_id, worker_signal& write_signal, http2_data_output_budget& output_budget, std::size_t acquired_slots, std::string_view bytes, http2_end_stream end_stream) {
    struct multi_submission_completion final {
        http2_data_output_budget& budget_;
        worker_signal& write_signal_;
        http_stream_id stream_id_;
        std::size_t uncommitted_slots_;
        ~multi_submission_completion() noexcept {
            if (uncommitted_slots_ != 0) {
                budget_.commit_acquired_slots(stream_id_, uncommitted_slots_, 0);
            }
            write_signal_.notify();
        }
    } completion{output_budget, write_signal, stream_id, acquired_slots};
    try {
        const auto max_bytes = acquired_slots != 0 ? acquired_slots * http2_data_output_credit_bytes : http2_data_output_credit_bytes;
        const auto progress = connection.submit_data(stream_id, bytes, end_stream, max_bytes);
        output_budget.commit_acquired_slots(stream_id, acquired_slots, progress.consumed_bytes_);
        completion.uncommitted_slots_ = 0;
        if (progress.status_ == http_data_submit_status::invalid_message) {
            return {.failure_ = http2_stream_data_write_status::content_length_exceeded};
        }
        return {.progress_ = progress};
    } catch (const std::logic_error&) {
        return {.failure_ = http2_stream_data_write_status::invalid_state};
    }
}

http2_stream_data_submit_result submit_http2_stream_data(ruvia::http2_connection& connection, http_stream_id stream_id, worker_signal& write_signal, http2_data_output_budget& output_budget, std::string_view bytes, http2_end_stream end_stream) {
    return submit_http2_stream_data_multi(connection, stream_id, write_signal, output_budget, bytes.empty() ? 0 : 1, bytes, end_stream);
}

task<http2_stream_data_write_status> write_http2_stream_data(ruvia::http2_connection& connection, http_stream_id stream_id, multiplexed_stream_signal* signal, worker_signal& write_signal, http2_data_output_budget& output_budget, std::string_view bytes, http2_end_stream end_stream, const bool* aborted) {
    // The caller owns the suffix until consumed. Each reservation covers only
    // encoded payload and remains charged through socket write completion.
    std::optional<multiplexed_stream_signal::output_operation_guard> operation;
    if (signal != nullptr) {
        operation.emplace(*signal);
    }
    for (;;) {
        if (aborted != nullptr && *aborted) {
            co_return http2_stream_data_write_status::local_aborted;
        }
        if (signal != nullptr && signal->terminated()) {
            co_return http2_stream_data_write_status::session_terminated;
        }
        if (signal == nullptr) {
            co_return http2_stream_data_write_status::peer_closed;
        }
        // Match the protocol engine's nghttp2 backpressure contract, including
        // empty END_STREAM DATA.
        std::size_t available_window = 0;
        if (!bytes.empty() || http2_ends_stream(end_stream)) {
            const auto window = connection.send_window_state(stream_id);
            if (!window || connection.stream_aborted(stream_id)) {
                co_return classify_aborted_write(signal, aborted);
            }
            if (window->available_ == 0) {
                if (!(co_await await_http2_send_window(connection, stream_id, signal, aborted))) {
                    co_return classify_aborted_write(signal, aborted);
                }
                const auto refreshed = connection.send_window_state(stream_id);
                available_window = refreshed ? refreshed->available_ : 0;
            } else {
                available_window = window->available_;
            }
        }
        std::size_t acquired_slots = 0;
        if (!bytes.empty()) {
            const auto sendable = available_window != 0 ? (std::min)(bytes.size(), available_window) : bytes.size();
            const auto needed_slots = (std::min)(http2_data_output_credit_slots, (sendable - 1) / http2_data_output_credit_bytes + 1);
            acquired_slots = output_budget.try_acquire_up_to(stream_id, needed_slots);
            if (acquired_slots == 0) {
                http2_data_output_budget::admission_wait admission(output_budget);
                while (!admission.try_acquire(stream_id)) {
                    co_await output_budget.wait();
                    if ((aborted != nullptr && *aborted) || signal->terminated() || connection.stream_aborted(stream_id)) {
                        co_return classify_aborted_write(signal, aborted);
                    }
                }
                acquired_slots = 1;
            }
        }
        const auto submitted = submit_http2_stream_data_multi(connection, stream_id, write_signal, output_budget, acquired_slots, bytes, end_stream);
        if (submitted.failure_) {
            co_return *submitted.failure_;
        }
        const auto& result_value = submitted.progress_;
        bytes.remove_prefix(result_value.consumed_bytes_);
        if (result_value.status_ == http_data_submit_status::complete) {
            co_return http2_stream_data_write_status::completed;
        }
        if (result_value.status_ == http_data_submit_status::closed) {
            co_return http2_stream_data_write_status::peer_closed;
        }
        if (result_value.status_ == http_data_submit_status::expectation_pending) {
            co_await signal->wait();
        }
    }
}

namespace {

[[nodiscard]] bool data_write_failed(http2_stream_data_write_status status) noexcept {
    switch (status) {
        case http2_stream_data_write_status::completed:
        case http2_stream_data_write_status::local_aborted:
        case http2_stream_data_write_status::session_terminated:
        case http2_stream_data_write_status::peer_closed:
            return false;
        case http2_stream_data_write_status::invalid_state:
        case http2_stream_data_write_status::content_length_exceeded:
            return true;
    }
    return true;
}

}  // namespace

http2_buffered_response_writer::http2_buffered_response_writer(http2_sans_io_session_engine& session, ruvia::http2_connection& connection, http2_sans_io_stream_runtime_table& stream_runtimes, worker_signal& write_signal, http2_data_output_budget& output_budget, response_file_io file_io) :
    session_(session),
    connection_(connection),
    stream_runtimes_(stream_runtimes),
    write_signal_(write_signal),
    output_budget_(output_budget),
    file_io_(std::move(file_io)),
    file_reads_(file_io_.worker_, http2_file_read_slots) {}
void http2_buffered_response_writer::wake_writer() noexcept {
    write_signal_.notify();
}

bool http2_buffered_response_writer::stream_ended(http_stream_id stream_id) const noexcept {
    if (connection_.stream_aborted(stream_id)) {
        return true;
    }
    auto* runtime = stream_runtimes_.find(stream_id);
    auto* signal = runtime != nullptr ? runtime->signal() : nullptr;
    return signal != nullptr && signal->terminated();
}

task<http2_stream_data_write_status> http2_buffered_response_writer::write_data(http_stream_id stream_id, std::string_view chunk, http2_end_stream end_stream) {
    auto* runtime = stream_runtimes_.find(stream_id);
    auto* signal = runtime != nullptr ? runtime->signal() : nullptr;
    return write_http2_stream_data(connection_, stream_id, signal, write_signal_, output_budget_, chunk, end_stream);
}

struct http2_buffered_response_writer::stream_adapter final {
    http2_buffered_response_writer& writer_;
    http_stream_id stream_id_;

    [[nodiscard]] bool stream_ended() const noexcept {
        return writer_.stream_ended(stream_id_);
    }
    void reset_internal_error() const noexcept {
        writer_.session_.reset_stream_no_throw(stream_id_, http2_error_code::internal_error);
    }
    void on_file_body_start() const noexcept {
        writer_.wake_writer();
    }
    [[nodiscard]] task<bool> await_send_capacity() const {
        auto* runtime = writer_.stream_runtimes_.find(stream_id_);
        return await_http2_send_window(writer_.connection_, stream_id_, runtime != nullptr ? runtime->signal() : nullptr);
    }
    [[nodiscard]] std::optional<std::size_t> available_send_capacity() const noexcept {
        const auto window = writer_.connection_.send_window_state(stream_id_);
        return window ? std::optional(window->available_) : std::nullopt;
    }
    [[nodiscard]] task<void> finish_file_body() const {
        if (co_await writer_.write_data(stream_id_, {}, http2_end_stream::end_stream) != http2_stream_data_write_status::completed) {
            reset_internal_error();
        } else if (auto* runtime = writer_.stream_runtimes_.find(stream_id_)) {
            runtime->mark_response_ended();
        }
    }
    [[nodiscard]] bool stream_aborted_before_chunk() const noexcept {
        return writer_.connection_.stream_aborted(stream_id_);
    }
    [[nodiscard]] task<http2_stream_data_write_status> write_file_chunk(std::string_view bytes) const {
        return writer_.write_data(stream_id_, bytes, http2_end_stream::keep_open);
    }
    [[nodiscard]] bool file_chunk_written(http2_stream_data_write_status status) const noexcept {
        if (data_write_failed(status)) {
            reset_internal_error();
        }
        return status == http2_stream_data_write_status::completed;
    }
    [[nodiscard]] std::optional<multiplexed_committed_head> submit_head(const http_response& response, http_buffered_response_write_plan write_plan) const {
        const auto head_result = writer_.connection_.submit_response_head(stream_id_, response, std::move(write_plan));
        if (!head_result) {
            const auto error = head_result.error();
            if (error != http_response_head_error::closed) {
                // Invalid final metadata cannot leave an open peer stream waiting
                // for a response that the transactional head submission rejected.
                writer_.session_.reset_stream_no_throw(stream_id_, error == http_response_head_error::peer_stream_limit_reached ? http2_error_code::cancel : http2_error_code::internal_error);
            }
            return std::nullopt;
        }
        if (auto* runtime = writer_.stream_runtimes_.find(stream_id_)) {
            runtime->mark_response_committed();
        }
        return multiplexed_committed_head{
            .status_ = head_result->body_plan().response_status(),
            .send_body_ = head_result->send_body(),
        };
    }
    void on_bodyless_committed() const noexcept {
        if (auto* runtime = writer_.stream_runtimes_.find(stream_id_)) {
            runtime->mark_response_ended();
        }
        writer_.wake_writer();
    }
    [[nodiscard]] bool try_write_memory_body_sync(std::string_view body, std::optional<std::string_view>& remaining_body) const {
        if (body.empty()) {
            on_bodyless_committed();
            return true;
        }
        if (writer_.try_submit_memory_body_sync(stream_id_, body)) {
            return true;
        }
        remaining_body = body;
        return false;
    }
    [[nodiscard]] task<void> write_memory_body(std::string_view body) const {
        if (body.empty()) {
            on_bodyless_committed();
            co_return;
        }
        if (writer_.try_submit_memory_body_sync(stream_id_, body)) {
            co_return;
        }
        const auto result_value = co_await writer_.write_data(stream_id_, body, http2_end_stream::end_stream);
        if (data_write_failed(result_value)) {
            reset_internal_error();
        } else if (result_value == http2_stream_data_write_status::completed) {
            if (auto* runtime = writer_.stream_runtimes_.find(stream_id_)) {
                runtime->mark_response_ended();
            }
        }
    }
};

bool http2_buffered_response_writer::try_submit_memory_body_sync(http_stream_id stream_id, std::string_view& body) {
    auto* runtime = stream_runtimes_.find(stream_id);
    auto* signal = runtime != nullptr ? runtime->signal() : nullptr;
    if (signal != nullptr && !signal->terminated() && !connection_.stream_aborted(stream_id)) {
        const auto window = connection_.send_window_state(stream_id);
        if (window && window->available_ != 0) {
            const auto sendable = (std::min<std::size_t>)(body.size(), window->available_);
            const auto needed_slots = (std::min)(http2_data_output_credit_slots, (sendable - 1) / http2_data_output_credit_bytes + 1);
            if (const auto acquired_slots = output_budget_.try_acquire_up_to(stream_id, needed_slots); acquired_slots != 0) {
                const auto submitted = submit_http2_stream_data_multi(connection_, stream_id, write_signal_, output_budget_, acquired_slots, body, http2_end_stream::end_stream);
                if (submitted.failure_) {
                    session_.reset_stream_no_throw(stream_id, http2_error_code::internal_error);
                    return true;
                }
                body.remove_prefix(submitted.progress_.consumed_bytes_);
                if (submitted.progress_.status_ == http_data_submit_status::complete || submitted.progress_.status_ == http_data_submit_status::closed) {
                    if (submitted.progress_.status_ == http_data_submit_status::complete && runtime != nullptr) {
                        runtime->mark_response_ended();
                    }
                    return true;
                }
                return false;
            }
        }
    }
    wake_writer();
    return false;
}

bool http2_buffered_response_writer::try_write_prepared_sync(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan, std::optional<std::string_view>& remaining_body, std::optional<http_status_code>& committed_status) {
    return try_write_multiplexed_prepared_sync(stream_adapter{*this, stream_id}, response, std::move(write_plan), remaining_body, committed_status);
}

task<multiplexed_buffered_response_write_result> http2_buffered_response_writer::finish_remaining_body(http_stream_id stream_id, std::string_view remaining_body, http_status_code committed_status) {
    if (!remaining_body.empty()) {
        const auto result_value = co_await write_data(stream_id, remaining_body, http2_end_stream::end_stream);
        if (data_write_failed(result_value)) {
            session_.reset_stream_no_throw(stream_id, http2_error_code::internal_error);
        } else if (result_value == http2_stream_data_write_status::completed) {
            if (auto* runtime = stream_runtimes_.find(stream_id)) {
                runtime->mark_response_ended();
            }
        }
    }
    co_return multiplexed_buffered_response_write_result{.committed_status_ = committed_status};
}

task<multiplexed_buffered_response_write_result> http2_buffered_response_writer::write(http_stream_id stream_id, const http_response& response, http_buffered_response_write_plan write_plan) {
    return write_multiplexed_buffered_response(stream_adapter{*this, stream_id}, file_reads_, file_io_, response, std::move(write_plan));
}

}  // namespace ruvia::detail
