#include "websocket_session.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <coroutine>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/error.hpp>

#include "connection_scanner.h"
#include "inbound_buffer_ops.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/crypto.h"
#include "ruvia/duplex_byte_transport.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/stop_token.h"
#include "ruvia/suspend_race.h"
#include "ruvia/task.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_connection.h"
#include "ruvia/websocket_session.h"
#include "ruvia/worker_cancellation.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "server_options.h"
#include "transport_stream_end.h"

namespace ruvia::detail {
namespace {

// Thrown only by throw_interrupted(): read_owned() recognizes an interruption
// by this type, so a write or transport failure that happens to carry the same
// error code keeps its own handling.
class websocket_interruption final : public std::system_error {
public:
    using std::system_error::system_error;
};

enum class websocket_liveness_decision : std::uint8_t {
    idle,
    send_ping,
    abort_transport,
};

[[nodiscard]] std::array<char, 8> websocket_heartbeat_payload(std::uint64_t challenge) noexcept {
    std::array<char, 8> payload_value{};
    for (std::size_t i = 0; i < payload_value.size(); ++i) {
        payload_value[i] = static_cast<char>(challenge >> ((payload_value.size() - 1 - i) * 8));
    }
    return payload_value;
}

[[nodiscard]] bool websocket_heartbeat_pong_matches(const websocket_liveness_state_type& state_value, std::string_view payload_value) noexcept {
    std::uint64_t challenge = 0;
    if (const auto* sending = std::get_if<websocket_sending_ping>(&state_value)) {
        challenge = sending->challenge_;
    } else if (const auto* awaiting = std::get_if<websocket_awaiting_pong>(&state_value)) {
        challenge = awaiting->challenge_;
    } else {
        return false;
    }
    const auto expected = websocket_heartbeat_payload(challenge);
    return payload_value == std::string_view(expected.data(), expected.size());
}

// The Pong wait is measured only while the reader can poll it. Restarting the
// window when that becomes true (or at every tick while it is false) keeps a
// Pong that was already buffered during a write from being timed out before
// the reader's next poll gets to it.
void restart_websocket_pong_window(websocket_liveness_state_type& state_value, std::int64_t now) noexcept {
    if (const auto* pong = std::get_if<websocket_awaiting_pong>(&state_value)) {
        state_value = websocket_awaiting_pong{now, pong->challenge_};
    }
}

void resume_websocket_pong_deadline(const websocket_lifecycle_options& options, websocket_liveness_state_type& state_value, bool pong_observable) noexcept {
    if (const auto* pong = std::get_if<websocket_awaiting_pong>(&state_value); pong != nullptr && pong_observable && options.heartbeat_.pong_timeout_.has_value()) {
        if (steady_now_ms() - pong->sent_at_ms_ >= options.heartbeat_.pong_timeout_->value().count()) {
            state_value = websocket_awaiting_pong{steady_stamp_ms(), pong->challenge_};
        }
    }
}

// pong_observable: an application read is polling the core and no write holds
// the lane, so a Pong that arrived can actually be seen. Only then does the
// Pong wait count; a peer that answered during a long write, or while no read
// is pending, is not dead (RFC 6455 section 5.5.3 only asks the peer to answer
// promptly). A write that stops making progress is still caught below.
[[nodiscard]] websocket_liveness_decision evaluate_websocket_liveness(const websocket_lifecycle_options& options, websocket_liveness_mode liveness_mode, const websocket_liveness_state_type& state_value, bool write_active, bool pong_observable, std::int64_t last_active_ms, std::int64_t now) noexcept {
    if (liveness_mode != websocket_liveness_mode::open) {
        const auto* close = std::get_if<websocket_awaiting_peer_close>(&state_value);
        return (liveness_mode == websocket_liveness_mode::awaiting_peer_close || liveness_mode == websocket_liveness_mode::awaiting_peer_eof) && close != nullptr && options.close_handshake_timeout_.has_value() && now - close->started_at_ms_ >= options.close_handshake_timeout_->value().count() ? websocket_liveness_decision::abort_transport : websocket_liveness_decision::idle;
    }

    if (!options.heartbeat_.ping_interval_.has_value()) {
        return websocket_liveness_decision::idle;
    }

    const auto ping_interval = options.heartbeat_.ping_interval_->value().count();
    const auto pong_timeout = options.heartbeat_.pong_timeout_->value().count();
    const auto* pong = std::get_if<websocket_awaiting_pong>(&state_value);
    if (pong != nullptr && pong_observable) {
        return now - pong->sent_at_ms_ >= pong_timeout ? websocket_liveness_decision::abort_transport : websocket_liveness_decision::idle;
    }
    // A write that holds the lane (including a heartbeat Ping) blocks the next
    // Ping, so a peer that neither reads nor sends would never be probed. Give
    // such a stall the same budget as an unanswered Ping. The two budgets are
    // compared in stages: their sum can overflow for long configured values.
    const auto idle_for = now - last_active_ms;
    if (write_active && idle_for >= ping_interval && idle_for - ping_interval >= pong_timeout) {
        return websocket_liveness_decision::abort_transport;
    }
    if (!std::holds_alternative<websocket_liveness_idle>(state_value)) {
        return websocket_liveness_decision::idle;
    }
    if (idle_for < ping_interval || write_active) {
        return websocket_liveness_decision::idle;
    }
    return websocket_liveness_decision::send_ping;
}

// Single-use awaiter that bridges duplex_byte_transport's native Asio hooks
// directly onto the caller's coroutine frame without a wrapper coroutine.
class duplex_asio_awaiter final {
public:
    using initiate_type = void (*)(void*, duplex_io_completion);

    duplex_asio_awaiter(void* context, initiate_type initiate) noexcept :
        context_(context),
        initiate_(initiate) {}
    duplex_asio_awaiter(const duplex_asio_awaiter&) = delete;
    duplex_asio_awaiter& operator=(const duplex_asio_awaiter&) = delete;
    duplex_asio_awaiter(duplex_asio_awaiter&&) = delete;
    duplex_asio_awaiter& operator=(duplex_asio_awaiter&&) = delete;
    void operator&() const = delete;

    [[nodiscard]] bool await_ready() const noexcept {
        return false;
    }

    [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) {
        continuation_ = continuation;
        initiate_(context_, duplex_io_completion{this, &complete});
        return state_.suspend(continuation);
    }

    [[nodiscard]] asio_completion<std::size_t> await_resume() {
        return state_.take_value();
    }

private:
    static void complete(void* raw, std::error_code ec, std::size_t bytes) {
        auto* self = static_cast<duplex_asio_awaiter*>(raw);
        const auto continuation = self->continuation_;
        if (self->state_.complete(asio_completion<std::size_t>(ec, bytes))) {
            continuation.resume();
        }
    }

    void* context_;
    initiate_type initiate_;
    std::coroutine_handle<> continuation_{};
    suspend_race_state<asio_completion<std::size_t>> state_;
};

[[nodiscard]] task<std::optional<websocket_message>> websocket_core_read_thunk(void* target, operation_options options) {
    return static_cast<websocket_session_core*>(target)->read(std::move(options));
}

[[nodiscard]] task<void> websocket_core_write_thunk(void* target, websocket_opcode opcode, std::string_view payload_value, bool compress, websocket_write_extent extent, operation_options options) {
    return static_cast<websocket_session_core*>(target)->write(opcode, payload_value, compress, extent, std::move(options));
}

[[nodiscard]] task<void> websocket_core_close_thunk(void* target, ::ruvia::websocket_close_options options, operation_options operation) {
    return static_cast<websocket_session_core*>(target)->close(options, std::move(operation));
}

void websocket_core_abort_thunk(void* target) noexcept {
    static_cast<websocket_session_core*>(target)->abort();
}

[[nodiscard]] std::optional<std::uint16_t> websocket_core_peer_close_code_thunk(void* target) noexcept {
    return static_cast<websocket_session_core*>(target)->peer_close_code();
}

[[nodiscard]] std::string_view websocket_core_peer_close_reason_thunk(void* target) noexcept {
    return static_cast<websocket_session_core*>(target)->peer_close_reason();
}

[[nodiscard]] const websocket_connection& websocket_core_protocol_thunk(void* target) noexcept {
    return static_cast<websocket_session_core*>(target)->protocol();
}

// Half of the shortest configured timeout, at most one second: a session
// without a scanner ticks this often, and not at all without a timeout.
[[nodiscard]] std::optional<std::chrono::milliseconds> websocket_liveness_interval(const websocket_lifecycle_options& lifecycle) noexcept {
    bool any = false;
    auto interval = std::chrono::milliseconds(1000);
    const auto tighten = [&](const std::optional<timeout_duration>& timeout) {
        if (timeout) {
            any = true;
            interval = (std::min)(interval, (std::max)(std::chrono::milliseconds(1), timeout->value() / 2));
        }
    };
    tighten(lifecycle.heartbeat_.ping_interval_);
    tighten(lifecycle.heartbeat_.pong_timeout_);
    tighten(lifecycle.close_handshake_timeout_);
    tighten(lifecycle.idle_timeout_);
    tighten(lifecycle.message_completion_timeout_);
    return any ? std::optional(interval) : std::nullopt;
}

// Owns the close reason before the operation starts, like websocket::close().
task<void> close_websocket_session(websocket_session_core& core, websocket_close_code code, std::string reason) {
    co_await core.close({.code_ = code, .reason_ = reason});
}

task<void> join_websocket_session(websocket_session_core& core) {
    co_await core.detach_and_drain_writes();
    if (auto failure = core.take_background_failure()) {
        std::rethrow_exception(failure);
    }
}

}  // namespace

void validate_websocket_lifecycle_options(const websocket_lifecycle_options& options) {
    const auto positive = [](const std::optional<timeout_duration>& timeout) {
        return !timeout.has_value() || timeout->value().count() > 0;
    };
    if (!positive(options.close_handshake_timeout_)) {
        throw std::invalid_argument("websocket close-handshake timeout must be greater than zero");
    }
    if (!positive(options.idle_timeout_)) {
        throw std::invalid_argument("websocket idle timeout must be greater than zero");
    }
    if (!positive(options.message_completion_timeout_)) {
        throw std::invalid_argument("websocket message completion timeout must be greater than zero");
    }
    const auto& heartbeat = options.heartbeat_;
    if (!heartbeat.ping_interval_.has_value()) {
        if (heartbeat.pong_timeout_.has_value()) {
            throw std::invalid_argument("websocket pong timeout requires a ping interval");
        }
        return;
    }
    if (heartbeat.ping_interval_->value().count() <= 0 || (heartbeat.pong_timeout_.has_value() && heartbeat.pong_timeout_->value().count() <= 0)) {
        throw std::invalid_argument("websocket heartbeat intervals must be greater than zero");
    }
}

websocket_lifecycle_options normalize_websocket_lifecycle_options(websocket_lifecycle_options options) {
    validate_websocket_lifecycle_options(options);
    auto& heartbeat = options.heartbeat_;
    if (heartbeat.ping_interval_.has_value() && !heartbeat.pong_timeout_.has_value()) {
        heartbeat.pong_timeout_ = heartbeat.ping_interval_;
    }
    return options;
}

task<void> websocket_write_lane::wait_for_idle(bool for_reader, duplex_read_check check) {
    try {
        for (;;) {
            check();
            if (!write_in_progress_ && (for_reader || !reader_waiting_)) {
                if (for_reader) {
                    // The caller claims the lane before any writer resumes.
                    reader_waiting_ = false;
                }
                co_return;
            }
            if (for_reader) {
                reader_waiting_ = true;
            }
            co_await signal_.wait();
        }
    } catch (...) {
        if (for_reader) {
            reader_waiting_ = false;
            signal_.notify();
        }
        throw;
    }
}

// One operation's deadline and stop token. Both deliver on this worker
// and only flag the interruption; the operation unwinds at its next wait.
class websocket_session_core::operation_interrupt_registration final {
public:
    operation_interrupt_registration(websocket_session_core& connection, operation_lane lane, const operation_options& options) {
        if (options.timeout_.has_value()) {
            (void)timer_.schedule(connection.worker_, options.timeout_->deadline_from(std::chrono::steady_clock::now()), [&connection, lane](worker_timer_status outcome) noexcept {
                if (outcome == worker_timer_status::expired) {
                    connection.interrupt(lane, operation_interrupt::timed_out);
                }
            });
        }
        if (options.stop_token_.stoppable()) {
            cancellation_.emplace(connection.cancellation_target(), lane == operation_lane::read ? connection.read_operation_id_ : connection.write_operation_id_);
            cancellation_->arm(options.stop_token_);
        }
    }

    operation_interrupt_registration(const operation_interrupt_registration&) = delete;
    operation_interrupt_registration& operator=(const operation_interrupt_registration&) = delete;

private:
    worker_timer_registration timer_;
    // Declared last: its reset joins a pending cancellation first.
    std::optional<worker_cancellation_registration<cancellation_target_type>> cancellation_;
};

class websocket_session_core::write_guard_type final {
public:
    explicit write_guard_type(websocket_session_core& connection, write_claim_type claim = write_claim_type::acquire, bool restart_pong = true) :
        connection_(connection),
        restart_pong_(restart_pong) {
        if (claim == write_claim_type::acquire) {
            if (connection_.write_lane_.write_in_progress()) {
                throw std::logic_error("concurrent websocket writes are not supported");
            }
            connection_.write_lane_.begin();
        } else if (!connection_.write_lane_.write_in_progress()) {
            std::terminate();
        }
    }

    void note_write() noexcept {
        restart_pong_ = true;
    }

    ~write_guard_type() {
        connection_.finish_write(restart_pong_);
    }

    write_guard_type(const write_guard_type&) = delete;
    write_guard_type& operator=(const write_guard_type&) = delete;

private:
    websocket_session_core& connection_;
    bool restart_pong_{true};
};

class websocket_session_core::write_operation_lease_type final {
public:
    explicit write_operation_lease_type(websocket_session_core& connection) :
        connection_(&connection) {
        if (connection_->write_active_) {
            connection_ = nullptr;
            throw std::logic_error("concurrent websocket writes are not supported");
        }
        connection_->write_active_ = true;
    }

    write_operation_lease_type(const write_operation_lease_type&) = delete;
    write_operation_lease_type& operator=(const write_operation_lease_type&) = delete;
    write_operation_lease_type(write_operation_lease_type&& other) noexcept :
        connection_(std::exchange(other.connection_, nullptr)) {}
    write_operation_lease_type& operator=(write_operation_lease_type&&) = delete;

    ~write_operation_lease_type() {
        if (connection_ != nullptr) {
            if (!connection_->worker_.is_current()) {
                std::terminate();
            }
            connection_->write_active_ = false;
            connection_->notify_write_idle();
        }
    }

private:
    websocket_session_core* connection_;
};

// Submits an application payload by reference. Its owner is the caller of
// write_owned(), which releases it once that write ends, so unless
// release() records that the flush took the payload off the protocol, the
// guard aborts protocol and transport: every exit after the submit,
// exceptions and frame destruction included, leaves no view the protocol
// could still copy or send.
class websocket_session_core::borrowed_frame_guard_type final {
public:
    borrowed_frame_guard_type(websocket_session_core& connection, websocket_opcode opcode, std::string_view payload, bool compress, websocket_write_extent extent) :
        connection_(&connection) {
        const websocket_frame_options options{.final_ = extent != websocket_write_extent::fragment, .compress_ = compress};
        const bool borrow = [&] {
            switch (connection.transport_.traits().write_borrow_policy_) {
                case duplex_write_borrow_policy::always:
                    return true;
                case duplex_write_borrow_policy::above_retained_threshold:
                    return payload.size() + 14 > websocket_retained_buffer_bytes;
                case duplex_write_borrow_policy::never:
                    return false;
            }
            return true;
        }();
        const auto status = borrow ? connection.protocol_.submit_frame(opcode, websocket_borrowed_payload(payload), options) : connection.protocol_.submit_frame(opcode, payload, options);
        if (!connection.accept_submitted_frame(status)) {
            connection_ = nullptr;
        }
    }

    borrowed_frame_guard_type(const borrowed_frame_guard_type&) = delete;
    borrowed_frame_guard_type& operator=(const borrowed_frame_guard_type&) = delete;

    ~borrowed_frame_guard_type() {
        if (connection_ != nullptr) {
            connection_->abort_transport(websocket_termination::aborted);
        }
    }

    // False when the protocol was no longer open and queued nothing.
    [[nodiscard]] bool submitted() const noexcept {
        return connection_ != nullptr;
    }

    // A completed flush drained the payload, or ended the protocol so it
    // never reads the view again.
    void release() noexcept {
        connection_ = nullptr;
    }

private:
    websocket_session_core* connection_;
};

class websocket_session_core::read_guard_type final {
public:
    explicit read_guard_type(websocket_session_core& connection) :
        connection_(&connection) {
        if (connection_->read_phase_ != read_phase_type::idle) {
            connection_ = nullptr;
            throw std::logic_error("concurrent websocket reads are not supported");
        }
        connection_->read_phase_ = read_phase_type::reserved;
    }

    read_guard_type(const read_guard_type&) = delete;
    read_guard_type& operator=(const read_guard_type&) = delete;
    read_guard_type(read_guard_type&& other) noexcept :
        connection_(std::exchange(other.connection_, nullptr)) {}
    read_guard_type& operator=(read_guard_type&&) = delete;

    void start() {
        if (connection_ == nullptr || connection_->read_phase_ != read_phase_type::reserved) {
            std::terminate();
        }
        connection_->read_phase_ = read_phase_type::active;
        connection_->resume_pong_window_on_read_start();
        connection_->resume_message_clock();
    }

    ~read_guard_type() {
        if (connection_ != nullptr) {
            if (!connection_->worker_.is_current()) {
                std::terminate();
            }
            connection_->read_phase_ = read_phase_type::idle;
            connection_->pause_message_clock();
            connection_->read_interrupt_.reset();
            connection_->reader_done_signal_.notify();
        }
    }

private:
    websocket_session_core* connection_;
};

websocket_session_core::websocket_session_core(duplex_byte_transport& transport, const worker_ref& worker_value, websocket_session_options options) :
    transport_(transport),
    worker_(worker_value),
    lifecycle_options_(normalize_websocket_lifecycle_options(options.lifecycle_)),
    buffer_reservation_(options.inbound_),
    receive_storage_reservation_(options.inbound_),
    protocol_(buffer_,
        [&] {
            auto& protocol_options = options.protocol_;
            if (protocol_options.role_ == websocket_connection_role::client && protocol_options.mask_key_generator_ == nullptr) {
                protocol_options.mask_key_generator_ = &generate_mask_key;
            }
            if (options.inbound_ != nullptr) {
                protocol_options.receive_storage_ = {.resize_ = &resize_receive_storage, .context_ = &receive_storage_reservation_};
            }
            return protocol_options;
        }()),
    subprotocol_(std::move(options.subprotocol_)),
    write_lane_(worker_),
    reader_done_signal_(worker_),
    background_tasks_(worker_),
    liveness_interval_(websocket_liveness_interval(lifecycle_options_)) {
    inbound_append(buffer_, buffer_reservation_, options.initial_bytes_.view());
}

websocket_session_core::~websocket_session_core() {
    if (facade_) {
        facade_->operation_scope_.close();
    }
    if (cancellation_target_) {
        cancellation_target_->detach(*this);
    }
}

void websocket_session_core::bind_scanner(connection_scanner::entry& entry) {
    scanner_entry_ = &entry;
    entry.register_periodic_check(periodic_check_, this, &websocket_session_core::heartbeat_tick_thunk);
}

std::shared_ptr<websocket_state> websocket_session_core::open() {
    require_current_worker();
    if (facade_ != nullptr || liveness_stopped_) {
        throw std::logic_error("websocket session was already opened");
    }
    auto state = std::make_shared<websocket_state>(worker_, this, subprotocol_, &websocket_core_read_thunk, &websocket_core_write_thunk, &websocket_core_close_thunk, &websocket_core_abort_thunk, &websocket_core_peer_close_code_thunk, &websocket_core_peer_close_reason_thunk, &websocket_core_protocol_thunk);
    facade_ = state;
    arm_liveness_timer();
    return state;
}

void websocket_session_core::arm_liveness_timer() noexcept {
    if (scanner_entry_ != nullptr || liveness_stopped_ || !liveness_interval_.has_value() || !liveness_active()) {
        return;
    }
    try {
        (void)liveness_timer_.schedule(worker_, std::chrono::steady_clock::now() + *liveness_interval_, [this](worker_timer_status outcome) noexcept {
            if (outcome != worker_timer_status::expired || liveness_stopped_) {
                return;
            }
            heartbeat_tick(steady_now_ms());
            arm_liveness_timer();
        });
    } catch (...) {
        abort_transport(websocket_termination::aborted);
    }
}

void websocket_session_core::heartbeat_tick_thunk(void* target, std::int64_t now) noexcept {
    static_cast<websocket_session_core*>(target)->heartbeat_tick(now);
}

bool websocket_session_core::generate_mask_key(void* /*context*/, websocket_mask_key_type& key) noexcept {
    return fill_random_bytes(key);
}

bool websocket_session_core::resize_receive_storage(void* context, std::size_t bytes) noexcept {
    try {
        static_cast<inbound_buffer_reservation*>(context)->resize_to(bytes);
        return true;
    } catch (const inbound_buffer_limit_error&) {
        return false;
    }
}

void websocket_session_core::throw_if_read_interrupted_thunk(void* target) {
    static_cast<const websocket_session_core*>(target)->throw_if_read_interrupted();
}

void websocket_session_core::throw_if_write_interrupted_thunk(void* target) {
    static_cast<const websocket_session_core*>(target)->throw_if_write_interrupted();
}

void websocket_session_core::touch_activity() noexcept {
    if (scanner_entry_ != nullptr) {
        scanner_entry_->touch();
    } else if (external_activity_ms_ != nullptr) {
        *external_activity_ms_ = steady_stamp_ms();
    } else {
        local_activity_ms_ = steady_stamp_ms();
    }
}

std::int64_t websocket_session_core::last_active_ms() const noexcept {
    if (scanner_entry_ != nullptr) {
        return scanner_entry_->last_active_ms();
    }
    return external_activity_ms_ != nullptr ? *external_activity_ms_ : local_activity_ms_;
}

void websocket_session_core::require_current_worker() const noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
}

void websocket_session_core::cancel_operation_by_id(std::uint64_t id) noexcept {
    if (id == 0) {
        return;
    }
    if (id == read_operation_id_) {
        interrupt(operation_lane::read, operation_interrupt::cancelled);
    } else if (id == write_operation_id_) {
        interrupt(operation_lane::write, operation_interrupt::cancelled);
    }
}

void websocket_session_core::abort() noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
    abort_transport(websocket_termination::aborted);
}

bool websocket_session_core::liveness_active() const noexcept {
    return protocol_.liveness_mode() != websocket_liveness_mode::inactive;
}

bool websocket_session_core::pong_observable() const noexcept {
    return !write_lane_.write_in_progress() && read_phase_ == read_phase_type::active;
}

void websocket_session_core::resume_pong_window_on_read_start() noexcept {
    resume_websocket_pong_deadline(lifecycle_options_, liveness_state_, pong_observable());
}

void websocket_session_core::finish_write(bool restart_pong) noexcept {
    write_lane_.release();
    if (restart_pong && std::holds_alternative<websocket_awaiting_pong>(liveness_state_)) {
        restart_websocket_pong_window(liveness_state_, steady_stamp_ms());
    }
    write_lane_.notify();
}

void websocket_session_core::heartbeat_tick(std::int64_t now) noexcept {
    if (protocol_.liveness_mode() == websocket_liveness_mode::open && transfer_deadline_lapsed(now)) {
        abort_transport(websocket_termination::timeout, true);
        return;
    }
    const bool observable = pong_observable();
    if (!observable) {
        restart_websocket_pong_window(liveness_state_, steady_stamp_ms());
    }
    switch (evaluate_websocket_liveness(lifecycle_options_, protocol_.liveness_mode(), liveness_state_, write_lane_.write_in_progress(), observable, last_active_ms(), now)) {
        case websocket_liveness_decision::idle:
            return;
        case websocket_liveness_decision::abort_transport:
            // A heartbeat or close timeout closes the connection.
            abort_transport(protocol_.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof ? protocol_.termination() : websocket_termination::timeout, true);
            return;
        case websocket_liveness_decision::send_ping:
            break;
    }
    if (write_lane_.reader_waiting()) {
        // Let an already blocked reader poll its buffered control frames
        // before a heartbeat tick claims the next message boundary.
        return;
    }

    liveness_state_ = websocket_sending_ping{++heartbeat_sequence_};
    write_lane_.begin();
    try {
        background_tasks_.spawn(write_heartbeat_ping());
    } catch (...) {
        finish_write();
        fail_background(std::current_exception());
        return;
    }
}

bool websocket_session_core::transfer_deadline_lapsed(std::int64_t now) const noexcept {
    if (const auto& idle = lifecycle_options_.idle_timeout_; idle.has_value() && !write_lane_.write_in_progress() && now - last_transfer_ms_ >= idle->value().count()) {
        return true;
    }
    return message_deadline_ms_.has_value() && now >= *message_deadline_ms_;
}

void websocket_session_core::track_message_completion() noexcept {
    const auto& timeout = lifecycle_options_.message_completion_timeout_;
    if (!timeout.has_value()) {
        return;
    }
    if (!protocol_.message_pending()) {
        message_deadline_ms_.reset();
    } else if (!message_deadline_ms_.has_value()) {
        message_deadline_ms_ = steady_deadline_ms(steady_stamp_ms(), timeout->value());
    }
}

void websocket_session_core::resume_message_clock() noexcept {
    if (message_remaining_ms_.has_value()) {
        message_deadline_ms_ = steady_deadline_ms(steady_stamp_ms(), std::chrono::milliseconds(*message_remaining_ms_));
        message_remaining_ms_.reset();
    }
}

void websocket_session_core::pause_message_clock() noexcept {
    if (message_deadline_ms_.has_value()) {
        message_remaining_ms_ = (std::max)(std::int64_t{0}, *message_deadline_ms_ - steady_now_ms());
        message_deadline_ms_.reset();
    }
}

task<void> websocket_session_core::write_heartbeat_ping() {
    write_guard_type write_guard(*this, write_claim_type::adopt);
    try {
        const auto* sending = std::get_if<websocket_sending_ping>(&liveness_state_);
        if (sending == nullptr) {
            co_return;
        }
        const auto challenge = sending->challenge_;
        const auto payload_value = websocket_heartbeat_payload(challenge);
        if (accept_submitted_frame(protocol_.submit_frame(websocket_opcode::ping, std::string_view(payload_value.data(), payload_value.size())))) {
            co_await flush_protocol_output_now();
        }
        // Ordinary I/O shares the activity timestamp and may update it while
        // this coroutine is suspended. The Pong deadline belongs to this
        // completed heartbeat write, so use its own timestamp.
        const auto ping_sent_at_ms = steady_stamp_ms();
        if (protocol_.liveness_mode() == websocket_liveness_mode::open && std::holds_alternative<websocket_sending_ping>(liveness_state_)) {
            liveness_state_ = websocket_awaiting_pong{ping_sent_at_ms, challenge};
        }
    } catch (...) {
        fail_background(std::current_exception());
    }
}

void websocket_session_core::fail_background(std::exception_ptr failure) noexcept {
    abort_transport(websocket_termination::aborted);
    if (background_failure_ == nullptr) {
        background_failure_ = std::move(failure);
    }
}

task<std::optional<websocket_message>> websocket_session_core::read(operation_options options) {
    require_current_worker();
    return read_owned(read_guard_type(*this), std::move(options));
}

const std::shared_ptr<websocket_session_core::cancellation_target_type>& websocket_session_core::cancellation_target() {
    if (!cancellation_target_) {
        cancellation_target_ = make_worker_cancellation_target(*this, worker_);
    }
    return cancellation_target_;
}

void websocket_session_core::interrupt(operation_lane lane, operation_interrupt reason) noexcept {
    if (lane == operation_lane::read) {
        if (read_phase_ != read_phase_type::active || read_interrupt_.has_value()) {
            return;
        }
        read_interrupt_ = reason;
        read_cancellation_.emit(asio::cancellation_type::terminal);
        // Wakes a reader waiting for its turn at the next message boundary.
        write_lane_.notify();
        return;
    }
    if (!write_active_ || write_interrupt_.has_value()) {
        return;
    }
    write_interrupt_ = reason;
    abort_transport(reason == operation_interrupt::timed_out ? websocket_termination::timeout : websocket_termination::aborted, true);
}

void websocket_session_core::throw_if_read_interrupted() const {
    if (read_interrupt_.has_value()) {
        throw_interrupted(*read_interrupt_, "websocket read");
    }
}

void websocket_session_core::throw_if_write_interrupted() const {
    if (write_interrupt_.has_value()) {
        throw_interrupted(*write_interrupt_, "websocket write");
    }
}

void websocket_session_core::throw_interrupted(operation_interrupt reason, const char* operation_name) {
    if (reason == operation_interrupt::timed_out) {
        throw websocket_interruption(std::make_error_code(std::errc::timed_out), operation_name);
    }
    throw websocket_interruption(std::make_error_code(std::errc::operation_canceled), operation_name);
}

task<std::optional<websocket_message>> websocket_session_core::read_owned(read_guard_type read_guard_value, operation_options options) {
    require_current_worker();
    std::optional<operation_interrupt> interrupted;
    {
        read_guard_type active_read(std::move(read_guard_value));
        active_read.start();
        if (options.stop_token_.stop_requested()) {
            throw_interrupted(operation_interrupt::cancelled, "websocket read cancelled");
        }
        const operation_interrupt_registration interrupt_registration(*this, operation_lane::read, options);
        const duplex_read_check check_interrupt{this, &throw_if_read_interrupted_thunk};
        try {
            for (;;) {
                std::optional<websocket_event> event;
                {
                    // RFC 6455 sections 5.5.1/5.5.2: poll() may queue an
                    // automatic Close/Pong. Reserve the next message boundary
                    // and retain the lane through that control output flush.
                    if (write_lane_.write_in_progress()) {
                        co_await write_lane_.wait_for_idle(true, check_interrupt);
                    }
                    write_guard_type write_guard(*this, write_claim_type::acquire, false);
                    if (auto polled = protocol_.next_event()) {
                        event.emplace(std::move(*polled));
                    }
                    track_message_completion();
                    if (event.has_value()) {
                        if (event->ping() != nullptr) {
                            write_guard.note_write();
                            co_await flush_protocol_output_now();
                        } else if (event->close() != nullptr || event->protocol_error() != nullptr || event->transport_end() != nullptr) {
                            if (const auto* close_event = event->close()) {
                                record_peer_close(*close_event);
                            }
                            liveness_state_ = event->close() != nullptr ? websocket_liveness_state_type(websocket_awaiting_peer_close{steady_stamp_ms()}) : websocket_liveness_state_type(websocket_liveness_idle{});
                            write_guard.note_write();
                            co_await flush_protocol_output_now();
                        }
                    }
                }
                if (!event.has_value()) {
                    if (!(co_await read_more())) {
                        // EOF is an abnormal websocket close when no peer Close was
                        // received. The core discards unsent WS output and plans the
                        // transport end.
                        if (write_lane_.write_in_progress()) {
                            co_await write_lane_.wait_for_idle(true, check_interrupt);
                        }
                        write_guard_type write_guard(*this);
                        protocol_.notify_transport_eof();
                        co_await flush_protocol_output_now();
                        close_stream();
                        break;
                    }
                    touch_activity();
                    last_transfer_ms_ = steady_stamp_ms();
                    continue;
                }

                if (const auto* message = event->message()) {
                    co_return *message;
                }
                if (event->ping() != nullptr) {
                    continue;
                }
                if (event->pong() != nullptr) {
                    if (websocket_heartbeat_pong_matches(liveness_state_, event->pong()->payload())) {
                        liveness_state_ = websocket_liveness_idle{};
                        touch_activity();
                    }
                    continue;
                }
                if (event->close() != nullptr || event->protocol_error() != nullptr || event->transport_end() != nullptr) {
                    // The poll's exclusive lane already flushed the protocol's
                    // Close/end-transport plan before this read completes.
                    if (protocol_.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof) {
                        continue;
                    }
                    break;
                }
                throw std::logic_error("unexpected WebSocket protocol event");
            }
        } catch (const websocket_interruption&) {
            if (!read_interrupt_.has_value()) {
                abort_transport(websocket_termination::aborted, true);
                throw;
            }
            interrupted = read_interrupt_;
        } catch (...) {
            abort_transport(websocket_termination::aborted, true);
            throw;
        }
    }
    if (interrupted.has_value()) {
        throw_interrupted(*interrupted, "websocket read");
    }
    if (protocol_.termination() == websocket_termination::eof) {
        transport_.on_eof_before_close();
    }
    co_return std::nullopt;
}

task<bool> websocket_session_core::read_more() {
    throw_if_read_interrupted();
    const bool between_frames = buffer_.empty();
    // Return a large frame's storage between frames on every transport, so a
    // long-lived session keeps only the retained watermark charged.
    if (between_frames && buffer_.capacity() > websocket_retained_buffer_bytes) {
        inbound_shrink_to(buffer_, buffer_reservation_, websocket_retained_buffer_bytes);
    }
    if (!transport_.traits().native_stream_) {
        try {
            const bool more = co_await transport_.read_more(buffer_, duplex_read_check{this, &throw_if_read_interrupted_thunk}, read_cancellation_.slot(), &buffer_reservation_);
            // Transports without an inbound budget grow uncharged; account here.
            buffer_reservation_.resize_to(buffer_.capacity());
            co_return more;
        } catch (const inbound_transport_error&) {
            if (protocol_.liveness_mode() != websocket_liveness_mode::inactive) {
                abort_transport(websocket_termination::io_error, true);
                throw;
            }
        }
        // This side already ended the session and aborted the stream.
        co_return false;
    }

    constexpr std::size_t min_read_bytes = 4096;
    constexpr std::size_t max_read_bytes = 64 * 1024;
    std::span<char> read_space;
    if (between_frames) {
        // Preserve the native socket's small idle read allocation and
        // retained storage for steady mid-size messages.
        const auto min_idle_bytes = small_frames_ ? websocket_idle_read_bytes : min_read_bytes;
        if (buffer_.capacity() < min_idle_bytes) {
            read_space = inbound_prepare(buffer_, buffer_reservation_, min_idle_bytes);
        } else {
            read_space = buffer_.prepare_spare();
            if (small_frames_ && read_space.size() > websocket_idle_read_bytes) {
                read_space = read_space.first(websocket_idle_read_bytes);
            } else if (read_space.size() > max_read_bytes) {
                read_space = read_space.first(max_read_bytes);
            }
        }
    } else {
        // Use the writable tail before growing an incomplete frame.
        read_space = buffer_.prepare_spare();
        if (read_space.empty()) {
            const auto needed = std::clamp(protocol_.needed_input_bytes(), min_read_bytes, max_read_bytes);
            read_space = inbound_prepare(buffer_, buffer_reservation_, needed);
        } else if (read_space.size() > max_read_bytes) {
            read_space = read_space.first(max_read_bytes);
        }
    }
    struct native_read_context final {
        duplex_byte_transport* transport_;
        std::span<char> read_space_;
        asio::cancellation_slot slot_;
    };
    native_read_context read_context{&transport_, read_space, read_cancellation_.slot()};
    // Only this read is cancelled: a TLS stream shields its own record
    // writes from the slot, so the engine resumes cleanly on the next read.
    const auto read_completion = co_await duplex_asio_awaiter(&read_context, [](void* raw, duplex_io_completion completion) {
        auto& ctx = *static_cast<native_read_context*>(raw);
        ctx.transport_->start_read_some(ctx.read_space_, ctx.slot_, completion);
    });
    const auto ec = read_completion.code();
    const auto bytes_read = read_completion.value();
    // The protocol maps EOF without a Close frame to abnormal closure.
    if (is_stream_read_end(ec) || (!ec && bytes_read == 0)) {
        co_return false;
    }
    if (ec) {
        // This side already ended the session and closed the stream.
        if (protocol_.liveness_mode() == websocket_liveness_mode::inactive) {
            co_return false;
        }
        if (read_interrupt_.has_value() && ec == asio::error::operation_aborted) {
            throw_interrupted(*read_interrupt_, "websocket read");
        }
        abort_transport(websocket_termination::io_error, true);
        throw inbound_transport_error(ec, "failed to read websocket bytes");
    }
    buffer_.commit(bytes_read);
    if (between_frames) {
        small_frames_ = bytes_read < websocket_idle_read_bytes;
    }
    co_return true;
}

task<void> websocket_session_core::write(websocket_opcode opcode, std::string_view payload_value, bool compress, websocket_write_extent extent, operation_options options) {
    require_current_worker();
    return write_owned(opcode, payload_value, write_operation_lease_type(*this), compress, extent, std::move(options));
}

task<void> websocket_session_core::write_owned(websocket_opcode opcode, std::string_view payload_value, write_operation_lease_type write_lease, bool compress, websocket_write_extent extent, operation_options options) {
    require_current_worker();
    std::optional<operation_interrupt> interrupted;
    {
        write_operation_lease_type active_write(std::move(write_lease));
        static_cast<void>(active_write);
        if (options.stop_token_.stop_requested()) {
            throw_interrupted(operation_interrupt::cancelled, "websocket write");
        }
        write_interrupt_.reset();
        const operation_interrupt_registration interrupt_registration(*this, operation_lane::write, options);
        try {
            if (write_lane_.blocked_for_writer()) {
                co_await write_lane_.wait_for_idle(false, duplex_read_check{this, &throw_if_write_interrupted_thunk});
            }
            write_guard_type write_guard(*this);
            // The caller keeps the payload alive until this write completes, so an
            // uncompressed frame is gathered from it instead of being copied.
            borrowed_frame_guard_type borrowed_frame(*this, opcode, payload_value, compress, extent);
            if (borrowed_frame.submitted()) {
                co_await flush_protocol_output_now();
                borrowed_frame.release();
            }
        } catch (...) {
            if (!write_interrupt_.has_value()) {
                throw;
            }
            interrupted = write_interrupt_;
        }
    }
    if (interrupted.has_value()) {
        throw_interrupted(*interrupted, "websocket write");
    }
}

task<void> websocket_session_core::close(::ruvia::websocket_close_options options, operation_options operation) {
    require_current_worker();
    return close_owned(options, std::move(operation), write_operation_lease_type(*this));
}

task<void> websocket_session_core::close_owned(::ruvia::websocket_close_options options, operation_options operation, write_operation_lease_type write_lease) {
    require_current_worker();
    std::optional<operation_interrupt> interrupted;
    bool handshake_timed_out = false;
    {
        write_operation_lease_type active_write(std::move(write_lease));
        static_cast<void>(active_write);
        if (operation.stop_token_.stop_requested()) {
            throw_interrupted(operation_interrupt::cancelled, "websocket close");
        }
        write_interrupt_.reset();
        const operation_interrupt_registration interrupt_registration(*this, operation_lane::write, operation);
        try {
            if (write_lane_.blocked_for_writer()) {
                co_await write_lane_.wait_for_idle(false, duplex_read_check{this, &throw_if_write_interrupted_thunk});
            }
            const auto reason = options.reason_.view();
            bool flush_output = false;
            {
                write_guard_type write_guard(*this);
                switch (protocol_.submit_close(options.code_, reason)) {
                    case websocket_close_submit_status::accepted:
                        // The deadline covers the Close write too: a peer that stops
                        // reading must not hold the flush below open past the timeout.
                        liveness_state_ = websocket_awaiting_peer_close{steady_stamp_ms()};
                        flush_output = true;
                        break;
                    case websocket_close_submit_status::already_closing:
                        flush_output = true;
                        break;
                    case websocket_close_submit_status::closed:
                        break;
                    case websocket_close_submit_status::invalid_code:
                        throw std::invalid_argument("invalid websocket close code");
                    case websocket_close_submit_status::invalid_reason:
                        throw std::invalid_argument("invalid websocket close reason");
                    case websocket_close_submit_status::reason_too_large:
                        throw std::invalid_argument("websocket close reason is too large");
                }
                if (flush_output) {
                    co_await flush_protocol_output_now();
                }
            }

            // RFC 6455 section 7.1.1: sending Close starts, but does not complete,
            // the handshake. A pending read keeps parsing input until the peer
            // Close arrives (or EOF/timeout aborts this transport) and then
            // returns nullopt; without one, close() reads itself. The core
            // suppresses application messages in this phase while still
            // validating frames and handling control traffic.
            const bool awaiting_peer_close = protocol_.liveness_mode() == websocket_liveness_mode::awaiting_peer_close;
            while (protocol_.liveness_mode() == websocket_liveness_mode::awaiting_peer_close || protocol_.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof) {
                if (read_phase_ != read_phase_type::idle) {
                    co_await reader_done_signal_.wait();
                } else {
                    (void)co_await read();
                }
            }
            handshake_timed_out = awaiting_peer_close && protocol_.termination() == websocket_termination::timeout;
        } catch (...) {
            if (!write_interrupt_.has_value()) {
                throw;
            }
        }
        interrupted = write_interrupt_;
    }
    if (interrupted.has_value()) {
        throw_interrupted(*interrupted, "websocket close");
    }
    if (handshake_timed_out) {
        // The peer never answered: an inbound connection end, not a handler fault.
        throw std::system_error(std::make_error_code(std::errc::timed_out), "websocket close handshake timed out");
    }
    if (protocol_.termination() == websocket_termination::eof) {
        transport_.on_eof_before_close();
    }
}

task<void> websocket_session_core::detach_and_drain_writes() {
    require_current_worker();
    if (facade_ && !facade_->owner_) {
        facade_->operation_scope_.seal();
    }
    periodic_check_.reset();
    liveness_stopped_ = true;
    liveness_timer_.cancel();
    // Teardown first cancels the transport operation that owns a suspended
    // write, then joins that write before the connection storage disappears.
    // Application writes can outlive the handler through the public facade just
    // as heartbeat writes can outlive the periodic callback, so both phases are
    // part of the same structured drain. Force a transport abort when active
    // I/O remains even if the protocol already committed its normal close.
    const bool has_active_io = read_phase_ == read_phase_type::active || write_lane_.write_in_progress();
    abort_transport(websocket_termination::aborted, has_active_io);
    while (has_operations_to_drain()) {
        if (read_phase_ != read_phase_type::idle) {
            co_await reader_done_signal_.wait();
        } else {
            co_await write_lane_.wait();
        }
    }
    co_await background_tasks_.join();
    if (facade_ && !facade_->owner_) {
        auto facade = std::exchange(facade_, nullptr);
        co_await facade->operation_scope_.close_and_join();
    } else {
        facade_.reset();
    }
}

void websocket_session_core::notify_write_idle() noexcept {
    write_lane_.notify();
}

bool websocket_session_core::accept_submitted_frame(websocket_frame_submit_status status) {
    switch (status) {
        case websocket_frame_submit_status::accepted:
            return true;
        case websocket_frame_submit_status::not_open:
            return false;
        case websocket_frame_submit_status::invalid_opcode:
            throw std::logic_error("invalid outbound websocket opcode");
        case websocket_frame_submit_status::message_too_large:
            throw std::invalid_argument("websocket message is too large");
        case websocket_frame_submit_status::invalid_text_payload:
            throw std::invalid_argument("websocket text payload is not valid UTF-8");
        case websocket_frame_submit_status::control_frame_too_large:
            throw std::invalid_argument("websocket control frame is too large");
        case websocket_frame_submit_status::message_in_progress:
            throw std::logic_error("a fragmented websocket message is in progress");
    }
    throw std::logic_error("unexpected websocket frame submit status");
}

task<void> websocket_session_core::flush_protocol_output_now() {
    struct flush_abort_guard final {
        websocket_session_core* connection_;
        websocket_termination cause_{websocket_termination::aborted};
        ~flush_abort_guard() noexcept {
            if (connection_ != nullptr) {
                connection_->abort_transport(cause_, true);
            }
        }
    } guard{this};
    const bool is_native = transport_.traits().native_stream_;
    for (;;) {
        const auto plan = protocol_.output_plan();
        const auto disposition = plan.disposition();
        const auto size = plan.size();
        if (size == 0 && disposition == websocket_transport_disposition::keep_open) {
            guard.connection_ = nullptr;
            co_return;
        }
        if (size != 0 || (!is_native && disposition == websocket_transport_disposition::end_transport)) {
            std::error_code ec;
            if (is_native) {
                // The server write_timeout_ bounds a native write stalled by a
                // peer that stopped reading, whatever the reader's phase. An
                // HTTP/2-adapted stream is bounded by its session's writer.
                std::optional<connection_scanner::entry::write_scope> write_stall_clock;
                if (scanner_entry_ != nullptr) {
                    write_stall_clock.emplace(*scanner_entry_);
                }
                struct native_write_context final {
                    duplex_byte_transport* transport_;
                    std::array<asio::const_buffer, 2> buffers_;
                };
                native_write_context write_context{
                    &transport_,
                    {asio::buffer(plan.bytes().data(), plan.bytes().size()), asio::buffer(plan.borrowed_bytes().data(), plan.borrowed_bytes().size())},
                };
                const auto write_result = co_await duplex_asio_awaiter(&write_context, [](void* raw, duplex_io_completion completion) {
                    auto& ctx = *static_cast<native_write_context*>(raw);
                    ctx.transport_->start_write_buffers(ctx.buffers_, completion);
                });
                ec = write_result.code();
            } else {
                // Only this boundary maps the protocol disposition onto the
                // multiplexed transport's stream end.
                const auto end = disposition == websocket_transport_disposition::end_transport ? http_stream_end::end : http_stream_end::keep_open;
                if (plan.borrowed_bytes().empty()) {
                    ec = co_await transport_.write_bytes(plan.bytes(), end);
                } else {
                    ec = co_await transport_.write_bytes(plan.bytes(), http_stream_end::keep_open);
                    if (!ec) {
                        ec = co_await transport_.write_bytes(plan.borrowed_bytes(), end);
                    }
                }
            }
            if (ec) {
                guard.cause_ = websocket_termination::io_error;
                if (protocol_.termination() == websocket_termination::timeout) {
                    throw std::system_error(std::make_error_code(std::errc::timed_out), "websocket write timed out");
                }
                throw inbound_transport_error(ec, "failed to write websocket bytes");
            }
        }
        if (protocol_.consume_output(size) != websocket_output_consume_status::drained) {
            std::terminate();
        }
        touch_activity();
        last_transfer_ms_ = steady_stamp_ms();
        if (disposition == websocket_transport_disposition::end_transport) {
            protocol_.commit_transport_end();
            guard.connection_ = nullptr;
            co_return;
        }
    }
}

void websocket_session_core::abort_transport(websocket_termination cause, bool force_transport) noexcept {
    liveness_state_ = websocket_liveness_idle{};
    const auto disposition = protocol_.abort(cause);
    if (force_transport || disposition == websocket_abort_disposition::abort_transport) {
        close_stream();
        notify_write_idle();
    }
}

void websocket_session_core::close_stream() noexcept {
    transport_.abort();
}

// The route retains the session until the complete middleware chain
// finishes, then converges here. close() is idempotent through the protocol
// core's typed close phase, so a handler that already closed itself is safe.
//
// A handler that failed is already past the upgrade, so its exception can only
// become a 1011 close code -- which tells the peer that something went wrong
// but not what, and is the last thing that references the failure. It, a
// failure to close, and a failed heartbeat write are reported
// here, since nothing after this frame holds any of them. The sink classifies
// each: a peer that resets instead of answering the Close, or a close-handshake
// timeout that aborted the transport, ends the connection normally.
task<void> finish_websocket_session(websocket_session& session, std::exception_ptr exception, const connection_failure_sink& connection_failure, std::string_view remote_address) {
    connection_failure.invoke(remote_address, exception);
    try {
        if (exception != nullptr) {
            co_await session.close({.code_ = websocket_close_status::internal_error, .reason_ = "internal server error"});
        } else {
            co_await session.close();
        }
    } catch (...) {
        connection_failure.invoke(remote_address, std::current_exception());
    }
    try {
        co_await session.join();
    } catch (...) {
        connection_failure.invoke(remote_address, std::current_exception());
    }
}

}  // namespace ruvia::detail

namespace ruvia {

websocket_session::websocket_session(duplex_byte_transport& transport, const worker_ref& worker, websocket_session_options options) {
    if (!worker.is_current()) {
        throw std::logic_error("websocket session must be created on its worker");
    }
    try {
        core_ = std::make_unique<detail::websocket_session_core>(transport, worker, std::move(options));
    } catch (...) {
        transport.abort();
        throw;
    }
}

websocket_session::~websocket_session() = default;

websocket websocket_session::open() & {
    return websocket(core_->open());
}

task<void> websocket_session::close(websocket_close_options options) & {
    core_->require_current_worker();
    return detail::close_websocket_session(*core_, options.code_, std::string(options.reason_.view()));
}

task<void> websocket_session::join() & {
    core_->require_current_worker();
    return detail::join_websocket_session(*core_);
}

}  // namespace ruvia
