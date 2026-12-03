#pragma once

#include <algorithm>
#include <array>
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
#include <variant>

#include <asio/cancellation_signal.hpp>

#include "connection_scanner.h"
#include "duplex_byte_transport.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/operation_scope.h"
#include "ruvia/task.h"
#include "ruvia/task_scope.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_connection.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"
#include "server_options.h"

namespace ruvia::detail {

// Whether a write submits a whole message or one fragment of one.
enum class websocket_write_extent : std::uint8_t {
    message,
    fragment,
    final_fragment,
};

// The one lifecycle check of server routes and clients.
void validate_websocket_lifecycle_options(const websocket_lifecycle_options& options);

// Validated options with an absent pong timeout defaulted to the ping interval.
[[nodiscard]] websocket_lifecycle_options normalize_websocket_lifecycle_options(websocket_lifecycle_options options);

class websocket_liveness_idle final {};

// The ping write and its Pong wait are separate states. A Pong may arrive as
// soon as the transport accepts the bytes and before the write coroutine is
// resumed, so the in-flight state must be visible to the reader without
// starting the timeout prematurely.
struct websocket_sending_ping final {
    std::uint64_t challenge_;
};

struct websocket_awaiting_pong final {
    std::int64_t sent_at_ms_;
    std::uint64_t challenge_;
};

struct websocket_awaiting_peer_close final {
    std::int64_t started_at_ms_;
};

using websocket_liveness_state_type = std::variant<websocket_liveness_idle, websocket_sending_ping, websocket_awaiting_pong, websocket_awaiting_peer_close>;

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

    [[nodiscard]] std::optional<std::uint16_t> code() const noexcept {
        return code_;
    }

    [[nodiscard]] std::string_view reason() const& noexcept RUVIA_LIFETIMEBOUND {
        return {reason_.data(), reason_size_};
    }
    std::string_view reason() const&& = delete;

private:
    std::optional<std::uint16_t> code_{};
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
class websocket_state final : public std::enable_shared_from_this<websocket_state> {
public:
    using read_type = task<std::optional<websocket_message>> (*)(void*, operation_options);
    using write_type = task<void> (*)(void*, websocket_opcode, std::string_view, bool, websocket_write_extent, operation_options);
    using close_type = task<void> (*)(void*, websocket_close_options, operation_options);
    using abort_type = void (*)(void*) noexcept;
    using peer_close_code_type = std::optional<std::uint16_t> (*)(void*) noexcept;
    using peer_close_reason_type = std::string_view (*)(void*) noexcept;
    using protocol_type = const websocket_connection& (*)(void*) noexcept;

    websocket_state(const worker_ref& worker, void* target, std::string_view subprotocol, read_type read, write_type write, close_type close, abort_type abort, peer_close_code_type peer_close_code, peer_close_reason_type peer_close_reason, protocol_type protocol) :
        worker_storage_(worker),
        worker_(&worker_storage_),
        target_(target),
        subprotocol_(subprotocol),
        read_(read),
        write_(write),
        close_(close),
        abort_(abort),
        peer_close_code_(peer_close_code),
        peer_close_reason_(peer_close_reason),
        protocol_(protocol) {
        operation_scope_.bind_worker(worker_storage_);
    }
    websocket_state(const websocket_state&) = delete;
    websocket_state& operator=(const websocket_state&) = delete;
    ~websocket_state() {
        if (operation_scope_.has_pending_operations() && !worker_->is_current()) {
            std::terminate();
        }
    }

    void require_active() const {
        if (!worker_->is_current()) {
            std::terminate();
        }
        if (!operation_scope_.active()) {
            throw std::logic_error("websocket lifetime has expired");
        }
    }
    [[nodiscard]] scoped_task<std::optional<websocket_message>> read(operation_options) &;
    scoped_task<void> send(websocket_message&&, websocket_send_options, operation_options) &;
    scoped_task<void> close(websocket_close_options, operation_options) &;
    void abort() & noexcept;
    websocket_message_writer begin_text(websocket_send_options) &;
    websocket_message_writer begin_binary(websocket_send_options) &;
    websocket_message_writer begin_message(websocket_opcode, bool);
    scoped_task<void> write(websocket_opcode, outbound_bytes, bool, operation_options, websocket_write_extent = websocket_write_extent::message);

    [[nodiscard]] std::string_view subprotocol() const noexcept {
        if (!worker_->is_current()) {
            std::terminate();
        }
        return operation_scope_.active() ? subprotocol_ : std::string_view{};
    }
    [[nodiscard]] std::optional<std::uint16_t> peer_close_code() const noexcept;
    [[nodiscard]] std::string_view peer_close_reason() const& noexcept;
    [[nodiscard]] websocket_termination termination() const noexcept;
    [[nodiscard]] std::uint64_t bytes_received() const noexcept;
    [[nodiscard]] std::uint64_t bytes_sent() const noexcept;

    worker_ref worker_storage_;
    const worker_ref* worker_;
    void* target_;
    std::string_view subprotocol_;
    read_type read_;
    write_type write_;
    close_type close_;
    abort_type abort_;
    peer_close_code_type peer_close_code_;
    peer_close_reason_type peer_close_reason_;
    protocol_type protocol_;
    bool read_active_{false};
    bool write_active_{false};
    bool message_send_active_{false};
    bool fragmented_message_active_{false};
    std::uint64_t fragmented_message_sequence_{0};
    operation_options defaults_;
    std::optional<timeout_duration> read_timeout_;
    std::shared_ptr<void> owner_;
    void (*retire_)(void*) noexcept {nullptr};
    operation_scope operation_scope_;
};

// Optional liveness & activity binding for websocket_session_core.
// Server sessions attach to their shared connection_scanner::entry; client
// sessions bind an activity timestamp and drive heartbeat_tick() from a
// single worker_timer_registration without constructing a scanner.
struct websocket_liveness_binding final {
    connection_scanner::entry* scanner_entry_{nullptr};
    std::int64_t* activity_ms_{nullptr};

    [[nodiscard]] static constexpr websocket_liveness_binding scanner(connection_scanner::entry& entry) noexcept {
        return {.scanner_entry_ = &entry, .activity_ms_ = nullptr};
    }

    [[nodiscard]] static constexpr websocket_liveness_binding external_clock(std::int64_t& activity_ms) noexcept {
        return {.scanner_entry_ = nullptr, .activity_ms_ = &activity_ms};
    }
};

// Non-template RFC 6455 session state machine compiled once in
// websocket_session.cpp over a borrowed duplex_byte_transport.
class websocket_session_core final {
public:
    websocket_session_core(duplex_byte_transport& transport, const worker_ref& worker_value, websocket_liveness_binding liveness, websocket_lifecycle_options lifecycle_options, protocol_byte_limit message_limit, std::string_view initial_bytes, websocket_connection_options protocol_options, std::string&& subprotocol_value, inbound_buffer_account* inbound = nullptr);
    websocket_session_core(duplex_byte_transport&, worker_ref&&, websocket_liveness_binding, websocket_lifecycle_options, protocol_byte_limit, std::string_view, websocket_connection_options, std::string&&, inbound_buffer_account* = nullptr) = delete;
    ~websocket_session_core();

    websocket_session_core(const websocket_session_core&) = delete;
    websocket_session_core& operator=(const websocket_session_core&) = delete;

    // A cancelled or timed-out read ends only its own wait: buffered input,
    // the read lane and the session stay intact for the next read.
    [[nodiscard]] task<std::optional<websocket_message>> read(operation_options options = {});
    // A cancelled or timed-out output operation aborts the session, since a
    // partly written frame cannot be withdrawn.
    [[nodiscard]] task<void> write(websocket_opcode opcode, std::string_view payload, bool compress, websocket_write_extent extent, operation_options options);
    // Claims only the write lane. A read already pending observes the peer
    // Close and returns nullopt; otherwise close() reads until it arrives.
    [[nodiscard]] task<void> close(::ruvia::websocket_close_options options = {}, operation_options operation = {});

    // Delivered on this worker by an operation's stop token.
    void cancel_operation_by_id(std::uint64_t id) noexcept;
    void abort() noexcept;
    void heartbeat_tick(std::int64_t now) noexcept;
    [[nodiscard]] bool liveness_active() const noexcept;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return *worker_;
    }
    const worker_ref& worker() const&& = delete;

    [[nodiscard]] std::string_view subprotocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return subprotocol_;
    }
    std::string_view subprotocol() const&& = delete;

    [[nodiscard]] std::optional<std::uint16_t> peer_close_code() const noexcept {
        return peer_close_.code();
    }

    [[nodiscard]] std::string_view peer_close_reason() const& noexcept RUVIA_LIFETIMEBOUND {
        return peer_close_.reason();
    }
    std::string_view peer_close_reason() const&& = delete;

    // The protocol core is the single owner of the termination cause and the
    // wire byte counters.
    [[nodiscard]] const websocket_connection& protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return protocol_;
    }
    const websocket_connection& protocol() const&& = delete;

    void require_current_worker() const noexcept;
    void bind_facade(const std::shared_ptr<websocket_state>& facade) noexcept {
        facade_ = facade;
    }
    [[nodiscard]] task<void> detach_and_drain_writes();
    // The failure of a heartbeat write. Those writes run detached
    // from any caller, so the session reports it once detach_and_drain_writes()
    // has aborted the transport and joined them.
    [[nodiscard]] std::exception_ptr take_background_failure() noexcept {
        return std::exchange(background_failure_, nullptr);
    }

private:
    enum class write_claim_type : std::uint8_t {
        acquire,
        adopt,
    };

    enum class read_phase_type : std::uint8_t {
        idle,
        reserved,
        active,
    };

    enum class operation_lane : std::uint8_t {
        read,
        write,
    };

    enum class operation_interrupt : std::uint8_t {
        cancelled,
        timed_out,
    };

    struct operation_interruption final {};
    class operation_interrupt_registration;
    class write_guard_type;
    class write_operation_lease_type;
    class borrowed_frame_guard_type;
    class read_guard_type;

    using cancellation_target_type = worker_cancellation_target<websocket_session_core>;

    static void heartbeat_tick_thunk(void* target, std::int64_t now) noexcept;
    static bool resize_receive_storage(void* context, std::size_t bytes) noexcept;
    static void throw_if_read_interrupted_thunk(void* target);
    static void throw_if_write_interrupted_thunk(void* target);

    void touch_activity() noexcept;
    [[nodiscard]] std::int64_t last_active_ms() const noexcept;
    void finish_write(bool restart_pong = true) noexcept;
    void resume_pong_window_on_read_start() noexcept;
    [[nodiscard]] bool pong_observable() const noexcept;
    [[nodiscard]] bool transfer_deadline_lapsed(std::int64_t now) const noexcept;
    void track_message_completion() noexcept;
    void resume_message_clock() noexcept;
    void pause_message_clock() noexcept;
    [[nodiscard]] task<std::optional<websocket_message>> read_owned(read_guard_type read_guard, operation_options options);
    [[nodiscard]] task<void> write_owned(websocket_opcode opcode, std::string_view payload, write_operation_lease_type write_lease, bool compress, websocket_write_extent extent, operation_options options);
    [[nodiscard]] task<void> close_owned(::ruvia::websocket_close_options options, operation_options operation, write_operation_lease_type write_lease);
    [[nodiscard]] task<void> write_heartbeat_ping();
    bool accept_submitted_frame(websocket_frame_submit_status status);
    [[nodiscard]] task<void> flush_protocol_output_now();
    [[nodiscard]] task<bool> read_more();
    [[nodiscard]] const std::shared_ptr<cancellation_target_type>& cancellation_target();
    void interrupt(operation_lane lane, operation_interrupt reason) noexcept;
    void throw_if_read_interrupted() const;
    void throw_if_write_interrupted() const;
    [[noreturn]] static void throw_interrupted(operation_interrupt reason, const char* operation_name);
    void close_stream() noexcept;
    void abort_transport(websocket_termination cause, bool force_transport = false) noexcept;
    void fail_background(std::exception_ptr failure) noexcept;
    void record_peer_close(const websocket_close_event& close_event) noexcept {
        peer_close_.record(close_event);
    }
    void notify_write_idle() noexcept;
    [[nodiscard]] bool has_operations_to_drain() const noexcept {
        return read_phase_ != read_phase_type::idle || write_active_ || write_lane_.write_in_progress();
    }

    std::shared_ptr<websocket_state> facade_;
    duplex_byte_transport& transport_;
    const worker_ref* worker_;
    connection_scanner::entry* scanner_entry_{nullptr};
    std::int64_t* external_activity_ms_{nullptr};
    std::int64_t local_activity_ms_{steady_stamp_ms()};
    websocket_lifecycle_options lifecycle_options_{};
    http_io_buffer buffer_;
    inbound_buffer_reservation buffer_reservation_{};
    // Fragment reassembly and inflate output inside protocol_, charged to the
    // same connection and worker budgets as buffer_.
    inbound_buffer_reservation receive_storage_reservation_{};
    websocket_connection protocol_;
    std::string subprotocol_;
    websocket_peer_close_info peer_close_{};
    websocket_write_lane write_lane_;
    worker_signal reader_done_signal_;
    bool write_active_{false};
    read_phase_type read_phase_{read_phase_type::idle};
    std::optional<operation_interrupt> read_interrupt_;
    std::optional<operation_interrupt> write_interrupt_;
    std::uint64_t read_operation_id_{0};
    std::uint64_t write_operation_id_{0};
    // Cancels only the transport read of an interrupted read().
    asio::cancellation_signal read_cancellation_;
    // Created by the first operation with a stop token; detached on destruction.
    std::shared_ptr<cancellation_target_type> cancellation_target_;
    websocket_liveness_state_type liveness_state_{websocket_liveness_idle{}};
    std::exception_ptr background_failure_;
    std::uint64_t heartbeat_sequence_{0};
    // Whether the last read between frames received less than
    // websocket_idle_read_bytes: the next such read then waits in a buffer of
    // that size.
    bool small_frames_{true};
    // When a frame byte was last read or written.
    std::int64_t last_transfer_ms_{steady_stamp_ms()};
    // The message clock: its deadline while a read is pending, or what remains
    // of its budget while none is.
    std::optional<std::int64_t> message_deadline_ms_;
    std::optional<std::int64_t> message_remaining_ms_;
    task_scope background_tasks_;
    // Declared last so destruction unregisters before any callback target state
    // starts to disappear.
    connection_scanner::periodic_check_registration periodic_check_;
};

// Thin stream-adapting wrapper around the compiled websocket_session_core.
template <typename stream_type>
class websocket_session_connection final {
public:
    static constexpr bool native_stream = is_native_duplex_stream<stream_type>;
    using stream_argument_type = std::conditional_t<native_stream, stream_type&, stream_type>;

    websocket_session_connection(stream_argument_type stream, const worker_ref& worker_value, connection_scanner::entry& scanner_entry, websocket_lifecycle_options lifecycle_options, protocol_byte_limit message_limit, std::string_view initial_bytes, websocket_connection_options protocol_options, std::string&& subprotocol_value, inbound_buffer_account* inbound = nullptr) :
        transport_(std::forward<stream_argument_type>(stream)),
        core_(transport_, worker_value, websocket_liveness_binding::scanner(scanner_entry), lifecycle_options, message_limit, initial_bytes, protocol_options, std::move(subprotocol_value), inbound) {}

    websocket_session_connection(stream_argument_type stream, const worker_ref& worker_value, websocket_liveness_binding liveness, websocket_lifecycle_options lifecycle_options, protocol_byte_limit message_limit, std::string_view initial_bytes, websocket_connection_options protocol_options, std::string&& subprotocol_value, inbound_buffer_account* inbound = nullptr) :
        transport_(std::forward<stream_argument_type>(stream)),
        core_(transport_, worker_value, liveness, lifecycle_options, message_limit, initial_bytes, protocol_options, std::move(subprotocol_value), inbound) {}

    websocket_session_connection(stream_argument_type, worker_ref&&, connection_scanner::entry&, websocket_lifecycle_options, protocol_byte_limit, std::string_view, websocket_connection_options, std::string&&, inbound_buffer_account* = nullptr) = delete;
    websocket_session_connection(stream_argument_type, worker_ref&&, websocket_liveness_binding, websocket_lifecycle_options, protocol_byte_limit, std::string_view, websocket_connection_options, std::string&&, inbound_buffer_account* = nullptr) = delete;

    websocket_session_connection(const websocket_session_connection&) = delete;
    websocket_session_connection& operator=(const websocket_session_connection&) = delete;

    static void close_stream(stream_type& stream) noexcept {
        if constexpr (!native_stream) {
            stream.abort();
        } else {
            ruvia::close_socket(stream.lowest_layer());
        }
    }

    [[nodiscard]] task<std::optional<websocket_message>> read(operation_options options = {}) {
        return core_.read(std::move(options));
    }
    [[nodiscard]] task<void> write(websocket_opcode opcode, std::string_view payload, bool compress, websocket_write_extent extent, operation_options options) {
        return core_.write(opcode, payload, compress, extent, std::move(options));
    }
    [[nodiscard]] task<void> close(::ruvia::websocket_close_options options = {}, operation_options operation = {}) {
        return core_.close(options, std::move(operation));
    }
    void abort() noexcept {
        core_.abort();
    }
    void heartbeat_tick(std::int64_t now) noexcept {
        core_.heartbeat_tick(now);
    }
    [[nodiscard]] bool liveness_active() const noexcept {
        return core_.liveness_active();
    }

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND {
        return core_.worker();
    }
    const worker_ref& worker() const&& = delete;

    [[nodiscard]] std::string_view subprotocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return core_.subprotocol();
    }
    std::string_view subprotocol() const&& = delete;

    [[nodiscard]] std::optional<std::uint16_t> peer_close_code() const noexcept {
        return core_.peer_close_code();
    }

    [[nodiscard]] std::string_view peer_close_reason() const& noexcept RUVIA_LIFETIMEBOUND {
        return core_.peer_close_reason();
    }
    std::string_view peer_close_reason() const&& = delete;

    [[nodiscard]] const websocket_connection& protocol() const& noexcept RUVIA_LIFETIMEBOUND {
        return core_.protocol();
    }
    const websocket_connection& protocol() const&& = delete;

    [[nodiscard]] stream_type& transport() & noexcept RUVIA_LIFETIMEBOUND {
        return transport_.underlying();
    }
    stream_type& transport() && = delete;

    [[nodiscard]] websocket_session_core& core() & noexcept RUVIA_LIFETIMEBOUND {
        return core_;
    }
    websocket_session_core& core() && = delete;

    [[nodiscard]] task<void> detach_and_drain_writes() {
        return core_.detach_and_drain_writes();
    }
    [[nodiscard]] std::exception_ptr take_background_failure() noexcept {
        return core_.take_background_failure();
    }

private:
    // Declared before core_ so the transport remains alive while core_
    // unregisters its scanner check, detaches cancellation, and closes.
    duplex_byte_transport_adapter<stream_type> transport_;
    websocket_session_core core_;
};

[[nodiscard]] std::shared_ptr<websocket_state> create_websocket_state(websocket_session_core& connection);

template <typename connection_type>
[[nodiscard]] websocket make_websocket_facade(connection_type& connection) {
    if constexpr (std::is_same_v<connection_type, websocket_session_core>) {
        return websocket(create_websocket_state(connection));
    } else {
        return websocket(create_websocket_state(connection.core()));
    }
}

[[nodiscard]] task<void> finish_websocket_session_core(websocket_session_core& connection, std::exception_ptr exception, const connection_failure_sink& connection_failure, std::string_view remote_address);

template <typename stream_type>
[[nodiscard]] task<void> finish_websocket_session(websocket_session_connection<stream_type>& connection, std::exception_ptr exception, const connection_failure_sink& connection_failure, std::string_view remote_address) {
    return finish_websocket_session_core(connection.core(), std::move(exception), connection_failure, remote_address);
}

}  // namespace ruvia::detail
