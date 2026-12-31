#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

#include <asio/cancellation_signal.hpp>
#include <tl/expected.hpp>

#include "realtime/websocket_liveness_clock.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/capability_scope.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/task.h"
#include "ruvia/task_group.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_scanner.h"
#include "server/server_options.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/duplex_byte_transport.h"
#include "transport/inbound_buffer.h"
#include "transport/tcp/duplex_byte_lane.h"

namespace ruvia {
namespace detail {
class websocket_runtime_core;
struct websocket_runtime_access;
}  // namespace detail

// What a completed opening handshake fixed, plus the runtime policy.
struct websocket_runtime_options final {
    // Role, negotiated permessage-deflate parameters and message limits. A
    // client without mask_key_generator_ masks frames with the CSPRNG (RFC
    // 6455 section 5.3). receive_storage_ is replaced when inbound_ is set.
    websocket_protocol_options protocol_{};
    // The subprotocol the handshake selected; empty when none.
    std::string subprotocol_{};
    // Validated and normalized like a route's: an unset pong timeout takes
    // the ping interval.
    websocket_lifecycle_options lifecycle_{};
    // Frame bytes the handshake already read past the HTTP head; copied
    // before the constructor returns.
    borrowed_text initial_bytes_{};
    // Charges frame buffering, fragment reassembly and inflate output. An
    // exhausted frame buffer throws std::bad_alloc; reassembly or inflate
    // exceeding the budget closes with 1009. Null leaves them uncharged.
    inbound_buffer_account* inbound_{nullptr};
};

// The WebSocket runtime over a caller-provided duplex_byte_transport: read
// and write lanes, automatic control frames, heartbeat, idle, message and
// close-handshake timeouts. It borrows the transport and stays at a stable
// address; construct, use and destroy it on its worker. Liveness is measured
// from completed transport reads and writes and runs from open() on.
class websocket_runtime final {
public:
    // Throws std::logic_error off `worker`, leaving the transport untouched;
    // any other failure, such as std::invalid_argument for invalid options,
    // aborts the transport first.
    websocket_runtime(duplex_byte_transport transport, const worker_ref& worker, websocket_runtime_options options);
    websocket_runtime(const websocket_runtime&) = delete;
    websocket_runtime& operator=(const websocket_runtime&) = delete;
    // A session whose websocket was opened must complete join() first.
    ~websocket_runtime();

    // The session's websocket, borrowing this session: after join() its
    // operations throw std::logic_error and its accessors return none and
    // zero. A second call throws std::logic_error.
    [[nodiscard]] websocket open() & RUVIA_LIFETIMEBOUND;

    // Ends the session gracefully: sends a Close with `options` unless one
    // was sent or the session ended, then waits for the peer's Close within
    // the close-handshake timeout. Throws like websocket::close(), and
    // std::logic_error while a websocket output operation is running.
    [[nodiscard]] task<tl::expected<void, std::error_code>> close(websocket_close_options options = {}) & RUVIA_LIFETIMEBOUND;

    // Ends a session that is still open by aborting the transport, then waits
    // for every websocket operation and heartbeat write to finish, and
    // rethrows the failure of a heartbeat write, which no caller observed. A
    // completed close handshake leaves the transport to its owner: a server
    // closes the TCP connection first (RFC 6455 section 7.1.1).
    [[nodiscard]] task<void> join() & RUVIA_LIFETIMEBOUND;

private:
    friend struct detail::websocket_runtime_access;
    std::unique_ptr<detail::websocket_runtime_core> core_;
};

}  // namespace ruvia

namespace ruvia::detail {

// Whether a write submits a whole message or one fragment of one.
enum class websocket_write_extent : std::uint8_t {
    message,
    fragment,
    final_fragment,
};

class websocket_peer_close_info final {
public:
    void record(const websocket_close_event& close_event) noexcept {
        code_ = close_event.close_code();
        const auto reason_value = close_event.reason();
        const auto count = (std::min)(reason_value.size(), reason_.size());
        if (count != 0) {
            std::char_traits<char>::copy(reason_.data(), reason_value.data(), count);
        }
        reason_size_ = static_cast<std::uint8_t>(count);
    }

    [[nodiscard]] std::optional<websocket_close_code> code() const noexcept {
        return code_;
    }

    [[nodiscard]] std::string_view reason() const& noexcept RUVIA_LIFETIMEBOUND {
        return {reason_.data(), reason_size_};
    }
    std::string_view reason() const&& = delete;

private:
    std::optional<websocket_close_code> code_{};
    std::array<char, 123> reason_{};
    std::uint8_t reason_size_{0};
};

class websocket_write_lane final {
public:
    explicit websocket_write_lane(const worker_ref& worker_value) :
        signal_(worker_value) {}
    websocket_write_lane(worker_ref&&) = delete;

    [[nodiscard]] bool write_in_progress() const noexcept {
        return write_in_progress_;
    }

    [[nodiscard]] bool reader_waiting() const noexcept {
        return reader_waiting_;
    }

    [[nodiscard]] bool blocked_for_writer() const noexcept {
        return write_in_progress_ || reader_waiting_;
    }

    void begin() noexcept {
        if (write_in_progress_) {
            std::terminate();
        }
        write_in_progress_ = true;
    }

    void release() noexcept {
        if (!write_in_progress_) {
            std::terminate();
        }
        write_in_progress_ = false;
    }

    void finish() noexcept {
        release();
        signal_.notify();
    }

    void notify() noexcept {
        signal_.notify();
    }

    [[nodiscard]] worker_signal::wait_operation wait() {
        return signal_.wait();
    }

    [[nodiscard]] task<void> wait_for_idle(bool for_reader, duplex_read_check check = {});

private:
    bool write_in_progress_{false};
    bool reader_waiting_{false};
    worker_signal signal_;
};

// Address-stable lane leases and capability scope shared by both endpoint roles.
// The client also retains its transport owner; server transports remain borrowed.
class websocket_state final {
public:
    websocket_state(const worker_ref& worker, websocket_runtime_core& core) :
        worker_(worker),
        core_(core),
        lane_(worker_) {}
    websocket_state(const websocket_state&) = delete;
    websocket_state& operator=(const websocket_state&) = delete;
    ~websocket_state() {
        if (lane_.scope().has_pending_operations() && !worker_.is_current()) {
            std::terminate();
        }
    }

    void require_active() const {
        lane_.require_active("websocket lifetime has expired");
    }
    [[nodiscard]] task<tl::expected<std::optional<websocket_message>, std::error_code>> read(operation_options) &;
    task<tl::expected<void, std::error_code>> send(websocket_message, websocket_send_options, operation_options) &;
    task<tl::expected<void, std::error_code>> close(websocket_close_options, operation_options) &;
    void abort() & noexcept;
    websocket_message_writer begin_text(websocket_send_options) &;
    websocket_message_writer begin_binary(websocket_send_options) &;
    websocket_message_writer begin_message(websocket_opcode, bool);
    task<tl::expected<void, std::error_code>> write(websocket_opcode, outbound_bytes, bool, operation_options, websocket_write_extent = websocket_write_extent::message, std::uint64_t message_id = 0);

    [[nodiscard]] std::string_view subprotocol() const noexcept;
    [[nodiscard]] std::optional<websocket_close_code> peer_close_code() const noexcept;
    [[nodiscard]] std::string_view peer_close_reason() const& noexcept;
    [[nodiscard]] websocket_termination termination() const noexcept;
    [[nodiscard]] std::uint64_t bytes_received() const noexcept;
    [[nodiscard]] std::uint64_t bytes_sent() const noexcept;

    const worker_ref worker_;
    // The session retires the lane scope before it destroys the core.
    websocket_runtime_core& core_;
    bool message_send_active_{false};
    bool fragmented_message_active_{false};
    std::uint64_t fragmented_message_sequence_{0};
    std::shared_ptr<void> owner_;
    void (*retire_)(void*) noexcept {nullptr};
    duplex_byte_lane lane_;
};

// Non-template RFC 6455 session state machine compiled once in
// websocket_runtime.cpp over a borrowed duplex_byte_transport; the public
// websocket_runtime owns it at a stable address.
class websocket_runtime_core final {
public:
    websocket_runtime_core(duplex_byte_transport transport, const worker_ref& worker_value, websocket_runtime_options options);
    ~websocket_runtime_core();

    websocket_runtime_core(const websocket_runtime_core&) = delete;
    websocket_runtime_core& operator=(const websocket_runtime_core&) = delete;

    // Liveness binding, chosen before the facade opens. A server session
    // shares its connection's scanner entry: the scanner ticks heartbeats and
    // native writes run its write stall clock. Every other session ticks from
    // its own worker timer and keeps activity in `activity_ms` when bound
    // (a transport that reports write progress there) or in its own clock.
    void bind_scanner(connection_scanner::entry& entry);
    void bind_activity_clock(std::int64_t& activity_ms) noexcept {
        external_activity_ms_ = &activity_ms;
    }
    // Issues the single facade and starts the liveness timer of a session
    // without a scanner.
    [[nodiscard]] std::shared_ptr<websocket_state> open();

    // A cancelled or timed-out read ends only its own wait: buffered input,
    // the read lane and the session stay intact for the next read.
    // Facade reads also claim the lane that protects borrowed message bytes.
    [[nodiscard]] task<tl::expected<std::optional<websocket_message>, std::error_code>> read(operation_options options = {}, duplex_byte_lane* facade_lane = nullptr);
    // A cancelled or timed-out output operation aborts the session, since a
    // partly written frame cannot be withdrawn.
    [[nodiscard]] task<tl::expected<void, std::error_code>> write(websocket_opcode opcode, std::string_view payload, bool compress, websocket_write_extent extent, operation_options options);
    // Claims only the write lane. A read already pending observes the peer
    // Close and returns nullopt; otherwise close() reads until it arrives.
    [[nodiscard]] task<tl::expected<void, std::error_code>> close(websocket_close_code code, std::string reason, operation_options operation = {});

    // Delivered on this worker by an operation's stop token.
    void cancel_operation_by_id(std::uint64_t id) noexcept;
    void abort() noexcept;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return worker_;
    }
    const worker_ref& worker() const&& = delete;

    [[nodiscard]] std::string_view subprotocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return subprotocol_;
    }
    std::string_view subprotocol() const&& = delete;

    [[nodiscard]] std::optional<websocket_close_code> peer_close_code() const noexcept {
        return peer_close_.code();
    }

    [[nodiscard]] std::string_view peer_close_reason() const& noexcept RUVIA_LIFETIMEBOUND {
        return peer_close_.reason();
    }
    std::string_view peer_close_reason() const&& = delete;

    // The protocol core is the single owner of the termination cause and the
    // wire byte counters.
    [[nodiscard]] const websocket_protocol& protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return protocol_;
    }
    const websocket_protocol& protocol() const&& = delete;

    void require_current_worker() const noexcept;
    [[nodiscard]] task<tl::expected<void, std::error_code>> attach_session_close(task<tl::expected<void, std::error_code>> operation) {
        return close_operations_.attach(std::move(operation));
    }
    [[nodiscard]] task<void> attach_session_join(task<void> operation) {
        return join_operations_.attach(std::move(operation));
    }
    // Seals a borrowed facade, stops the liveness timer, aborts the transport
    // and joins every operation, heartbeat write and facade operation.
    [[nodiscard]] task<void> detach_and_drain_writes();
    // The failure of a heartbeat write. Those writes run detached
    // from any caller, so the session reports it once detach_and_drain_writes()
    // has aborted the transport and joined them.
    [[nodiscard]] std::exception_ptr take_background_failure() noexcept {
        return std::exchange(background_failure_, nullptr);
    }

private:
    enum class write_boundary : std::uint8_t {
        writer,
        reader_poll,
        heartbeat_handoff,
    };

    enum class pong_window_policy : std::uint8_t {
        preserve,
        restart,
    };

    enum class transport_abort_mode : std::uint8_t {
        follow_protocol,
        force,
    };

    enum class operation_lane : std::uint8_t {
        read,
        write,
    };

    enum class operation_abort_guard : std::uint8_t {
        cancelled,
        timed_out,
    };

    class operation_interrupt_registration;
    class write_guard_type;
    class write_operation_lease_type;
    class borrowed_frame_guard_type;
    class read_guard_type;

    using cancellation_target_type = worker_cancellation_target<websocket_runtime_core>;

    static void heartbeat_tick_thunk(void* target, std::int64_t now) noexcept;
    static bool generate_mask_key(void* context, websocket_mask_key& key) noexcept;
    static bool resize_receive_storage(void* context, std::size_t bytes) noexcept;
    static void throw_if_read_interrupted_thunk(void* target);
    static void throw_if_write_interrupted_thunk(void* target);

    void heartbeat_tick(std::int64_t now) noexcept;
    [[nodiscard]] bool liveness_active() const noexcept;
    void arm_liveness_timer() noexcept;
    void touch_activity() noexcept;
    [[nodiscard]] std::int64_t last_active_ms() const noexcept;
    void finish_write(pong_window_policy pong_window) noexcept;
    void resume_pong_window_on_read_start() noexcept;
    void track_message_completion() noexcept;
    void resume_message_clock() noexcept;
    void pause_message_clock() noexcept;
    [[nodiscard]] task<tl::expected<void, std::error_code>> write_owned(websocket_opcode opcode, std::string_view payload, write_operation_lease_type write_lease, bool compress, websocket_write_extent extent, operation_options options);
    [[nodiscard]] task<void> write_heartbeat_ping();
    bool accept_submitted_frame(websocket_frame_submit_status status);
    [[nodiscard]] task<void> flush_protocol_output_now();
    [[nodiscard]] task<bool> read_more();
    [[nodiscard]] const std::shared_ptr<cancellation_target_type>& cancellation_target();
    void interrupt(operation_lane lane, operation_abort_guard reason) noexcept;
    void throw_if_read_interrupted() const;
    void throw_if_write_interrupted() const;
    [[noreturn]] static void throw_interrupted(operation_abort_guard reason, const char* operation_name);
    void close_stream() noexcept;
    void abort_transport(websocket_termination cause, transport_abort_mode mode) noexcept;
    void fail_background(std::exception_ptr failure) noexcept;
    void record_peer_close(const websocket_close_event& close_event) noexcept {
        peer_close_.record(close_event);
    }
    void notify_write_idle() noexcept;
    [[nodiscard]] bool has_operations_to_drain() const noexcept {
        return reading_ || write_active_ || write_lane_.write_in_progress();
    }

    std::shared_ptr<websocket_state> facade_;
    duplex_byte_transport transport_;
    // Owned: signals, scopes and the facade borrow it.
    worker_ref worker_;
    connection_scanner::entry* scanner_entry_{nullptr};
    std::int64_t* external_activity_ms_{nullptr};
    std::int64_t local_activity_ms_{steady_stamp_ms()};
    websocket_liveness_clock liveness_clock_;
    http_io_buffer buffer_;
    inbound_buffer_reservation buffer_reservation_{};
    // Fragment reassembly and inflate output inside protocol_, charged to the
    // same connection and worker budgets as buffer_.
    inbound_buffer_reservation receive_storage_reservation_{};
    websocket_protocol protocol_;
    std::string subprotocol_;
    websocket_peer_close_info peer_close_{};
    websocket_write_lane write_lane_;
    worker_signal reader_done_signal_;
    bool write_active_{false};
    bool reading_{false};
    std::optional<operation_abort_guard> read_interrupt_;
    std::optional<operation_abort_guard> write_interrupt_;
    std::uint64_t read_operation_id_{0};
    std::uint64_t write_operation_id_{0};
    // Cancels only the transport read of an interrupted read().
    asio::cancellation_signal read_cancellation_;
    // Created by the first operation with a stop token; detached on destruction.
    std::shared_ptr<cancellation_target_type> cancellation_target_;
    std::exception_ptr background_failure_;
    // Whether the last read between frames received less than
    // websocket_idle_read_bytes: the next such read then waits in a buffer of
    // that size.
    bool small_frames_{true};
    task_group background_tasks_;
    // Tracks cold/in-flight websocket_runtime::close() and join() tasks so
    // unstarted cold frames are retired before core_ dies and unjoined
    // in-flight operations terminate on destruction.
    capability_scope close_operations_;
    capability_scope join_operations_;
    bool liveness_stopped_{false};
    // Declared last so destruction unregisters before any callback target state
    // starts to disappear.
    connection_scanner::periodic_check_registration periodic_check_;
    worker_timer_registration liveness_timer_;
};

// Reaches the core of a public session to bind server-only liveness.
struct websocket_runtime_access final {
    [[nodiscard]] static websocket_runtime_core& core(websocket_runtime& session) noexcept {
        return *session.core_;
    }
};

// A stream adapter and the public session over it.
template <typename stream_type>
class websocket_session_connection final {
public:
    static constexpr bool native_stream = asio_duplex_stream<stream_type>;
    using stream_argument_type = std::conditional_t<native_stream, stream_type&, stream_type>;

    websocket_session_connection(stream_argument_type stream, const worker_ref& worker_value, websocket_runtime_options options) :
        transport_(std::forward<stream_argument_type>(stream)),
        session_(transport_.transport(), worker_value, std::move(options)) {}

    websocket_session_connection(const websocket_session_connection&) = delete;
    websocket_session_connection& operator=(const websocket_session_connection&) = delete;

    static void close_stream(stream_type& stream) noexcept {
        if constexpr (!native_stream) {
            stream.abort();
        } else {
            ruvia::close_socket(stream.lowest_layer());
        }
    }

    [[nodiscard]] stream_type& transport() & noexcept RUVIA_LIFETIMEBOUND {
        return transport_.underlying();
    }
    stream_type& transport() && = delete;

    [[nodiscard]] websocket_runtime& session() & noexcept RUVIA_LIFETIMEBOUND {
        return session_;
    }
    websocket_runtime& session() && = delete;

private:
    // Declared before session_ so the transport remains alive while the
    // session unregisters its liveness checks, detaches cancellation, and closes.
    duplex_byte_transport_adapter<stream_type> transport_;
    websocket_runtime session_;
};

[[nodiscard]] task<void> finish_websocket_session(websocket_runtime& session, std::exception_ptr exception, const connection_failure_sink& connection_failure, std::string_view remote_address);

}  // namespace ruvia::detail
