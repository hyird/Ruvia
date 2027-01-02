#include "realtime/websocket_runtime.h"

#include <algorithm>
#include <array>
#include <chrono>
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

#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/error.hpp>

#include "host/worker_io_completion.h"
#include "ruvia/crypto.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_client_types.h"
#include "ruvia/lane_lease.h"
#include "ruvia/operation_abort.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/websocket.h"
#include "ruvia/websocket_protocol.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/inbound_buffer_ops.h"
#include "server/server_options.h"
#include "transport/duplex_byte_transport.h"
#include "transport/inbound_buffer.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {
namespace {

// Thrown only by throw_interrupted(): read() recognizes an interruption
// by this type, so a write or transport failure that happens to carry the same
// error code keeps its own handling.
class websocket_interruption final : public std::system_error {
public:
    using std::system_error::system_error;
};

[[nodiscard]] websocket_pong_observation websocket_pong_observation_for(const websocket_write_lane& write_lane, bool reading) noexcept {
    if (write_lane.write_in_progress()) {
        return websocket_pong_observation::write_in_progress;
    }
    return reading ? websocket_pong_observation::observable : websocket_pong_observation::no_active_read;
}

task<void> join_websocket_session(websocket_runtime_core& core) {
    co_await core.detach_and_drain_writes();
    if (auto failure = core.take_background_failure()) {
        std::rethrow_exception(failure);
    }
}

}  // namespace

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

// Admission must precede even a buffered read or an immediately writable
// frame. Only interruption after admission needs to touch the transport.
class websocket_runtime_core::operation_interrupt_registration final {
public:
    operation_interrupt_registration(websocket_runtime_core& connection, operation_lane lane, const operation_options& options) :
        connection_(connection),
        lane_(lane),
        guard_(connection.worker_, options, function_ref<void() noexcept>::from_member<&operation_interrupt_registration::interrupt>(*this), lane == operation_lane::read ? "websocket read" : "websocket write") {}

private:
    void interrupt() noexcept {
        connection_.interrupt(lane_, guard_.cause() == operation_abort_cause::timed_out ? interrupt_reason::timed_out : interrupt_reason::cancelled);
    }

    websocket_runtime_core& connection_;
    operation_lane lane_;
    operation_abort_guard guard_;
};

class websocket_runtime_core::write_guard_type final {
public:
    explicit write_guard_type(websocket_runtime_core& connection, write_boundary boundary) :
        connection_(connection),
        pong_window_(boundary == write_boundary::reader_poll ? pong_window_policy::preserve : pong_window_policy::restart) {
        if (boundary != write_boundary::heartbeat_handoff) {
            if (connection_.write_lane_.write_in_progress()) {
                throw std::logic_error("concurrent websocket writes are not supported");
            }
            connection_.write_lane_.begin();
        } else if (!connection_.write_lane_.write_in_progress()) {
            std::terminate();
        }
    }

    void note_write() noexcept {
        pong_window_ = pong_window_policy::restart;
    }

    ~write_guard_type() {
        connection_.finish_write(pong_window_);
    }

    write_guard_type(const write_guard_type&) = delete;
    write_guard_type& operator=(const write_guard_type&) = delete;

private:
    websocket_runtime_core& connection_;
    pong_window_policy pong_window_;
};

class websocket_runtime_core::write_operation_lease_type final {
public:
    explicit write_operation_lease_type(websocket_runtime_core& connection) :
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
            connection_->write_lane_.notify();
        }
    }

private:
    websocket_runtime_core* connection_;
};

// Submits an application payload by reference. Its owner is the caller of
// write_owned(), which releases it once that write ends, so unless
// release() records that the flush took the payload off the protocol, the
// guard aborts protocol and transport: every exit after the submit,
// exceptions and frame destruction included, leaves no view the protocol
// could still copy or send.
class websocket_runtime_core::borrowed_frame_guard_type final {
public:
    borrowed_frame_guard_type(websocket_runtime_core& connection, websocket_opcode opcode, std::string_view payload, bool compress, websocket_write_extent extent) :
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
        const auto status = borrow ? connection.protocol_.submit_borrowed_frame(opcode, payload, options) : connection.protocol_.submit_frame(opcode, payload, options);
        if (!connection.accept_submitted_frame(status)) {
            connection_ = nullptr;
        }
    }

    borrowed_frame_guard_type(const borrowed_frame_guard_type&) = delete;
    borrowed_frame_guard_type& operator=(const borrowed_frame_guard_type&) = delete;

    ~borrowed_frame_guard_type() {
        if (connection_ != nullptr) {
            connection_->abort_transport(websocket_termination::aborted, transport_abort_mode::follow_protocol);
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
    websocket_runtime_core* connection_;
};

class websocket_runtime_core::read_guard_type final {
public:
    explicit read_guard_type(websocket_runtime_core& connection) :
        connection_(connection) {
        if (connection_.reading_) {
            throw std::logic_error("concurrent websocket reads are not supported");
        }
        connection_.reading_ = true;
        connection_.resume_pong_window_on_read_start();
        connection_.resume_message_clock();
    }

    read_guard_type(const read_guard_type&) = delete;
    read_guard_type& operator=(const read_guard_type&) = delete;

    ~read_guard_type() {
        if (!connection_.worker_.is_current()) {
            std::terminate();
        }
        connection_.reading_ = false;
        connection_.pause_message_clock();
        connection_.read_interrupt_.reset();
        connection_.reader_done_signal_.notify();
    }

private:
    websocket_runtime_core& connection_;
};

websocket_runtime_core::websocket_runtime_core(duplex_byte_transport transport, const worker_ref& worker_value, websocket_runtime_options options) :
    transport_(transport),
    worker_(worker_value),
    liveness_clock_(options.lifecycle_, steady_stamp_ms()),
    buffer_reservation_(options.inbound_),
    receive_storage_reservation_(options.inbound_),
    protocol_(buffer_,
        [&] {
            auto& protocol_options = options.protocol_;
            if (protocol_options.role_ == websocket_protocol_role::client && protocol_options.mask_key_generator_ == nullptr) {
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
    role_(options.protocol_.role_),
    background_tasks_(worker_),
    close_operations_(worker_),
    join_operations_(worker_) {
    inbound_append(buffer_, buffer_reservation_, options.initial_bytes_.view());
}

websocket_runtime_core::~websocket_runtime_core() {
    join_operations_.close();
    close_operations_.close();
    if (facade_) {
        facade_->lane_.scope().close();
    }
}

void websocket_runtime_core::bind_scanner(connection_scanner::entry& entry) {
    scanner_entry_ = &entry;
    entry.register_periodic_check(periodic_check_, this, &websocket_runtime_core::heartbeat_tick_thunk);
}

std::shared_ptr<websocket_state> websocket_runtime_core::open() {
    require_current_worker();
    if (facade_ != nullptr || liveness_stopped_) {
        throw std::logic_error("websocket session was already opened");
    }
    auto state = std::make_shared<websocket_state>(worker_, *this);
    facade_ = state;
    if (protocol_.liveness_mode() == websocket_liveness_mode::open) {
        arm_liveness_timer();
    }
    return state;
}

void websocket_runtime_core::arm_liveness_timer() noexcept {
    const auto interval = liveness_clock_.tick_interval();
    if (scanner_entry_ != nullptr || liveness_stopped_ || !interval.has_value() || !liveness_active()) {
        return;
    }
    try {
        const bool scheduled = liveness_timer_.schedule(worker_, std::chrono::steady_clock::now() + *interval, [this](worker_timer_status outcome) noexcept {
            if (liveness_stopped_) {
                return;
            }
            if (outcome == worker_timer_status::cancelled) {
                abort();
                return;
            }
            heartbeat_tick(steady_now_ms());
            arm_liveness_timer();
        });
        if (!scheduled) {
            abort();
        }
    } catch (...) {
        fail_background(std::current_exception());
    }
}

void websocket_runtime_core::heartbeat_tick_thunk(void* target, std::int64_t now) noexcept {
    static_cast<websocket_runtime_core*>(target)->heartbeat_tick(now);
}

bool websocket_runtime_core::generate_mask_key(void* /*context*/, websocket_mask_key& key) noexcept {
    return fill_random_bytes(key);
}

bool websocket_runtime_core::resize_receive_storage(void* context, std::size_t bytes) noexcept {
    try {
        static_cast<inbound_buffer_reservation*>(context)->resize_to(bytes);
        return true;
    } catch (const inbound_buffer_limit_error&) {
        return false;
    }
}

void websocket_runtime_core::throw_if_read_interrupted_thunk(void* target) {
    static_cast<const websocket_runtime_core*>(target)->throw_if_read_interrupted();
}

void websocket_runtime_core::throw_if_write_interrupted_thunk(void* target) {
    static_cast<const websocket_runtime_core*>(target)->throw_if_write_interrupted();
}

void websocket_runtime_core::touch_activity() noexcept {
    if (scanner_entry_ != nullptr) {
        scanner_entry_->touch();
    } else if (external_activity_ms_ != nullptr) {
        *external_activity_ms_ = steady_stamp_ms();
    } else {
        local_activity_ms_ = steady_stamp_ms();
    }
}

std::int64_t websocket_runtime_core::last_active_ms() const noexcept {
    if (scanner_entry_ != nullptr) {
        return scanner_entry_->last_active_ms();
    }
    return external_activity_ms_ != nullptr ? *external_activity_ms_ : local_activity_ms_;
}

void websocket_runtime_core::require_current_worker() const noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
}

void websocket_runtime_core::abort() noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
    abort_transport(websocket_termination::aborted, transport_abort_mode::follow_protocol);
}

bool websocket_runtime_core::liveness_active() const noexcept {
    return protocol_.liveness_mode() != websocket_liveness_mode::inactive;
}

void websocket_runtime_core::resume_pong_window_on_read_start() noexcept {
    const auto observation = websocket_pong_observation_for(write_lane_, reading_);
    if (observation == websocket_pong_observation::observable && liveness_clock_.awaiting_pong()) {
        liveness_clock_.resume_pong_window_on_read_start(observation, steady_now_ms(), steady_stamp_ms());
    }
}

void websocket_runtime_core::finish_write(pong_window_policy pong_window) noexcept {
    if (pong_window == pong_window_policy::restart && liveness_clock_.awaiting_pong()) {
        liveness_clock_.restart_pong_window(steady_stamp_ms());
    }
    write_lane_.finish();
}

void websocket_runtime_core::heartbeat_tick(std::int64_t now) noexcept {
    const auto observation = websocket_pong_observation_for(write_lane_, reading_);
    const auto mode = protocol_.liveness_mode();
    const auto stamp_ms = observation != websocket_pong_observation::observable && liveness_clock_.awaiting_pong() ? steady_stamp_ms() : now;
    switch (liveness_clock_.evaluate_tick(mode, observation, last_active_ms(), now, stamp_ms)) {
        case websocket_liveness_decision::idle:
            return;
        case websocket_liveness_decision::abort_transport:
            // A heartbeat, idle, message, or close timeout closes the connection.
            abort_transport(mode == websocket_liveness_mode::awaiting_peer_eof ? protocol_.termination() : websocket_termination::timeout, transport_abort_mode::force);
            return;
        case websocket_liveness_decision::send_ping:
            break;
    }
    if (write_lane_.reader_waiting()) {
        // Let an already blocked reader poll its buffered control frames
        // before a heartbeat tick claims the next message boundary.
        return;
    }

    liveness_clock_.begin_ping_send();
    write_lane_.begin();
    try {
        background_tasks_.spawn(write_heartbeat_ping());
    } catch (...) {
        finish_write(pong_window_policy::restart);
        fail_background(std::current_exception());
        return;
    }
}

void websocket_runtime_core::track_message_completion(bool delivered) noexcept {
    if (!liveness_clock_.options().message_completion_timeout_.has_value()) {
        return;
    }
    // After delivery, pending bytes belong to the next message. Its budget
    // starts on the next read, not at the first fragment of this one.
    const bool pending = !delivered && protocol_.message_pending();
    liveness_clock_.track_message_completion(pending, pending ? steady_stamp_ms() : 0);
}

void websocket_runtime_core::resume_message_clock() noexcept {
    liveness_clock_.resume_message_clock(steady_stamp_ms());
}

void websocket_runtime_core::pause_message_clock() noexcept {
    liveness_clock_.pause_message_clock(steady_now_ms());
}

task<void> websocket_runtime_core::write_heartbeat_ping() {
    write_guard_type write_guard(*this, write_boundary::heartbeat_handoff);
    try {
        const auto challenge = liveness_clock_.pending_ping_challenge();
        if (!challenge.has_value()) {
            co_return;
        }
        const auto payload_value = websocket_liveness_clock::format_heartbeat_payload(*challenge);
        if (accept_submitted_frame(protocol_.submit_frame(websocket_opcode::ping, std::string_view(payload_value.data(), payload_value.size())))) {
            co_await flush_protocol_output_now();
        }
        // Ordinary I/O shares the activity timestamp and may update it while
        // this coroutine is suspended. The Pong deadline belongs to this
        // completed heartbeat write, so use its own timestamp.
        liveness_clock_.complete_ping_send(protocol_.liveness_mode(), *challenge, steady_stamp_ms());
    } catch (...) {
        fail_background(std::current_exception());
    }
}

void websocket_runtime_core::fail_background(std::exception_ptr failure) noexcept {
    abort_transport(websocket_termination::aborted, transport_abort_mode::follow_protocol);
    if (background_failure_ == nullptr) {
        background_failure_ = std::move(failure);
    }
}

void websocket_runtime_core::interrupt(operation_lane lane, interrupt_reason reason) noexcept {
    if (lane == operation_lane::read) {
        if (!reading_ || read_interrupt_.has_value()) {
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
    abort_transport(reason == interrupt_reason::timed_out ? websocket_termination::timeout : websocket_termination::aborted, transport_abort_mode::force);
}

void websocket_runtime_core::throw_if_read_interrupted() const {
    if (read_interrupt_.has_value()) {
        throw_interrupted(*read_interrupt_, "websocket read");
    }
}

void websocket_runtime_core::throw_if_write_interrupted() const {
    if (write_interrupt_.has_value()) {
        throw_interrupted(*write_interrupt_, "websocket write");
    }
}

void websocket_runtime_core::throw_interrupted(interrupt_reason reason, const char* operation_name) {
    if (reason == interrupt_reason::timed_out) {
        throw websocket_interruption(std::make_error_code(std::errc::timed_out), operation_name);
    }
    throw websocket_interruption(std::make_error_code(std::errc::operation_canceled), operation_name);
}

task<tl::expected<std::optional<websocket_message>, std::error_code>> websocket_runtime_core::read(operation_options options, duplex_byte_lane* facade_lane) {
    require_current_worker();
    std::optional<lane_lease> facade_lease;
    if (facade_lane != nullptr) {
        facade_lease.emplace(facade_lane->claim_read("concurrent websocket reads are not supported"));
    }
    std::optional<interrupt_reason> interrupted;
    std::optional<std::error_code> io_error;
    {
        const read_guard_type active_read(*this);
        std::optional<operation_interrupt_registration> interrupt_registration;
        try {
            interrupt_registration.emplace(*this, operation_lane::read, options);
        } catch (const std::system_error& error) {
            co_return tl::unexpected(error.code());
        }
        const duplex_read_check check_interrupt{this, &throw_if_read_interrupted_thunk};
        try {
            for (;;) {
                // A cancelled read must not consume a buffered message, even
                // when the preceding automatic Pong completed successfully.
                throw_if_read_interrupted();
                std::optional<websocket_event> event;
                {
                    // RFC 6455 sections 5.5.1/5.5.2: poll() may queue an
                    // automatic Close/Pong. Reserve the next message boundary
                    // and retain the lane through that control output flush.
                    if (write_lane_.write_in_progress()) {
                        co_await write_lane_.wait_for_idle(true, check_interrupt);
                    }
                    write_guard_type write_guard(*this, write_boundary::reader_poll);
                    if (auto polled = protocol_.next_event()) {
                        event.emplace(std::move(*polled));
                    }
                    track_message_completion(event && event->message());
                    if (event.has_value()) {
                        const auto* close_event = event->close();
                        const bool ending = close_event != nullptr || event->protocol_error() != nullptr || event->transport_end() != nullptr;
                        if (ending) {
                            if (close_event != nullptr) {
                                record_peer_close(*close_event);
                                liveness_clock_.enter_awaiting_peer_close(steady_stamp_ms());
                            } else {
                                liveness_clock_.reset();
                            }
                        }
                        if (ending || event->ping() != nullptr) {
                            write_guard.note_write();
                            co_await flush_protocol_output_now();
                            // A failed connection has no closing handshake to
                            // finish (RFC 6455 §7.1.7). Multiplexed writes have
                            // already ended the stream; never reset their FIN.
                            if (event->protocol_error() != nullptr && transport_.traits().native_stream_) {
                                close_stream();
                            }
                        }
                    }
                }
                if (!event.has_value()) {
                    if (!(co_await read_more())) {
                        // A queued EOF can outlive cancellation of this read.
                        throw_if_read_interrupted();
                        // EOF is an abnormal websocket close when no peer Close was
                        // received. The core discards unsent WS output and plans the
                        // transport end.
                        if (write_lane_.write_in_progress()) {
                            co_await write_lane_.wait_for_idle(true, check_interrupt);
                        }
                        write_guard_type write_guard(*this, write_boundary::writer);
                        protocol_.notify_transport_eof();
                        co_await flush_protocol_output_now();
                        // Multiplexed transports already submitted END_STREAM.
                        // Aborting here can replace the pending FIN with a reset.
                        if (transport_.traits().native_stream_) {
                            close_stream();
                        }
                        break;
                    }
                    touch_activity();
                    liveness_clock_.record_transfer(steady_stamp_ms());
                    continue;
                }

                if (const auto* message = event->message()) {
                    co_return std::optional<websocket_message>(*message);
                }
                if (event->ping() != nullptr) {
                    continue;
                }
                if (event->pong() != nullptr) {
                    if (liveness_clock_.on_pong_received(event->pong()->text())) {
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
            // A terminal event can suspend to flush its reply without a
            // subsequent poll. Preserve the handshake but report a stop
            // delivered during that flush to the interrupted reader.
            throw_if_read_interrupted();
        } catch (const websocket_interruption& error) {
            if (!read_interrupt_.has_value()) {
                abort_transport(websocket_termination::aborted, transport_abort_mode::force);
                io_error = error.code();
            } else {
                interrupted = read_interrupt_;
            }
        } catch (const std::system_error& error) {
            abort_transport(websocket_termination::io_error, transport_abort_mode::force);
            io_error = error.code();
        } catch (...) {
            abort_transport(websocket_termination::aborted, transport_abort_mode::force);
            throw;
        }
    }
    if (interrupted.has_value()) {
        co_return tl::unexpected(std::make_error_code(*interrupted == interrupt_reason::timed_out ? std::errc::timed_out : std::errc::operation_canceled));
    }
    if (io_error.has_value()) {
        // A concurrent close delegates the handshake to this reader. Its
        // wakeup alone cannot distinguish a peer Close from a stream reset.
        reader_failure_ = *io_error;
        co_return tl::unexpected(*io_error);
    }
    if (role_ == websocket_protocol_role::client && protocol_.termination() == websocket_termination::eof) {
        co_return tl::unexpected(make_error_code(http_client_errc::websocket_eof_before_close));
    }
    co_return std::optional<websocket_message>{std::nullopt};
}

task<bool> websocket_runtime_core::read_more() {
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
    // Only this read is cancelled: a TLS stream shields its own record
    // writes from the slot, so the engine resumes cleanly on the next read.
    const auto read_completion = co_await worker_io_awaiter([this, read_space, slot = read_cancellation_.slot()](duplex_io_completion completion) {
        transport_.start_read_some(read_space, slot, completion);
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
        throw inbound_transport_error(ec, "failed to read websocket bytes");
    }
    buffer_.commit(bytes_read);
    if (between_frames) {
        small_frames_ = bytes_read < websocket_idle_read_bytes;
    }
    co_return true;
}

task<tl::expected<void, std::error_code>> websocket_runtime_core::write(websocket_opcode opcode, std::string_view payload_value, bool compress, websocket_write_extent extent, operation_options options) {
    require_current_worker();
    return write_owned(opcode, payload_value, write_operation_lease_type(*this), compress, extent, std::move(options));
}

task<tl::expected<void, std::error_code>> websocket_runtime_core::write_owned(websocket_opcode opcode, std::string_view payload_value, write_operation_lease_type write_lease, bool compress, websocket_write_extent extent, operation_options options) {
    require_current_worker();
    std::optional<interrupt_reason> interrupted;
    std::optional<std::error_code> io_error;
    {
        write_operation_lease_type active_write(std::move(write_lease));
        static_cast<void>(active_write);
        write_interrupt_.reset();
        try {
            const operation_interrupt_registration interrupt_registration(*this, operation_lane::write, options);
            if (write_lane_.blocked_for_writer()) {
                co_await write_lane_.wait_for_idle(false, duplex_read_check{this, &throw_if_write_interrupted_thunk});
            }
            write_guard_type write_guard(*this, write_boundary::writer);
            // The caller keeps the payload alive until this write completes, so an
            // uncompressed frame is gathered from it instead of being copied.
            borrowed_frame_guard_type borrowed_frame(*this, opcode, payload_value, compress, extent);
            if (borrowed_frame.submitted()) {
                co_await flush_protocol_output_now();
                borrowed_frame.release();
            } else {
                io_error = std::make_error_code(std::errc::not_connected);
            }
        } catch (const std::system_error& error) {
            io_error = error.code();
        }
        // Cancellation may win after the transport has queued a successful
        // write completion, not just on the exceptional path.
        interrupted = write_interrupt_;
    }
    if (interrupted.has_value()) {
        co_return tl::unexpected(std::make_error_code(*interrupted == interrupt_reason::timed_out ? std::errc::timed_out : std::errc::operation_canceled));
    }
    if (io_error.has_value()) {
        co_return tl::unexpected(*io_error);
    }
    co_return tl::expected<void, std::error_code>{};
}

task<tl::expected<void, std::error_code>> websocket_runtime_core::close(websocket_close_code code, std::string reason, operation_options operation) {
    require_current_worker();
    // Both the session owner and the facade may initiate the handshake.
    // A running read can handle the peer Close, but a borrowed send pins
    // its input even before it starts. Exclude it through any reader handoff.
    std::optional<lane_lease> facade_write;
    std::optional<lane_lease> borrowed_send;
    std::optional<lane_lease> facade_read;
    if (facade_) {
        facade_write.emplace(facade_->lane_.claim_write("websocket close cannot overlap an output operation"));
        borrowed_send.emplace(acquire_lane(facade_->message_send_active_, "websocket close cannot overlap a message send"));
        facade_read.emplace(facade_->lane_.try_claim_read());
    }
    std::optional<interrupt_reason> interrupted;
    std::optional<std::error_code> io_error;
    bool awaiting_peer_close = false;
    {
        const write_operation_lease_type active_write(*this);
        static_cast<void>(active_write);
        reader_failure_.clear();
        write_interrupt_.reset();
        try {
            const operation_interrupt_registration interrupt_registration(*this, operation_lane::write, operation);
            if (write_lane_.blocked_for_writer()) {
                co_await write_lane_.wait_for_idle(false, duplex_read_check{this, &throw_if_write_interrupted_thunk});
            }
            bool flush_output = false;
            {
                write_guard_type write_guard(*this, write_boundary::writer);
                switch (protocol_.submit_close(code, reason)) {
                    case websocket_close_submit_status::accepted:
                        // The deadline covers the Close write too: a peer that stops
                        // reading must not hold the flush below open past the timeout.
                        liveness_clock_.enter_awaiting_peer_close(steady_stamp_ms());
                        // The transport owner may close without opening a facade.
                        if (!facade_) {
                            arm_liveness_timer();
                        }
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
                    // A timeout may win even if the write completion already
                    // queued by the transport reports success.
                    awaiting_peer_close = protocol_.liveness_mode() == websocket_liveness_mode::awaiting_peer_close;
                    co_await flush_protocol_output_now();
                }
            }

            // RFC 6455 section 7.1.1: sending Close starts, but does not complete,
            // the handshake. A pending read keeps parsing input until the peer
            // Close arrives (or EOF/timeout aborts this transport) and then
            // returns nullopt; without one, close() reads itself. The core
            // suppresses application messages in this phase while still
            // validating frames and handling control traffic.
            while (protocol_.liveness_mode() == websocket_liveness_mode::awaiting_peer_close || protocol_.liveness_mode() == websocket_liveness_mode::awaiting_peer_eof) {
                if (reading_) {
                    co_await reader_done_signal_.wait();
                } else {
                    const auto read_res = co_await read();
                    if (!read_res) {
                        io_error = read_res.error();
                        break;
                    }
                }
            }
        } catch (const std::system_error& error) {
            io_error = error.code();
        }
        interrupted = write_interrupt_;
    }
    if (interrupted.has_value()) {
        co_return tl::unexpected(std::make_error_code(*interrupted == interrupt_reason::timed_out ? std::errc::timed_out : std::errc::operation_canceled));
    }
    if (io_error.has_value()) {
        co_return tl::unexpected(*io_error);
    }
    if (reader_failure_) {
        co_return tl::unexpected(reader_failure_);
    }
    if (awaiting_peer_close) {
        // A read ends normally on abort or timeout, but neither completes
        // the pending handshake. A later idempotent close has no such wait.
        if (protocol_.termination() == websocket_termination::aborted) {
            co_return tl::unexpected(std::make_error_code(std::errc::operation_canceled));
        }
        if (protocol_.termination() == websocket_termination::timeout) {
            co_return tl::unexpected(std::make_error_code(std::errc::timed_out));
        }
    }
    if (role_ == websocket_protocol_role::client && protocol_.termination() == websocket_termination::eof) {
        co_return tl::unexpected(make_error_code(http_client_errc::websocket_eof_before_close));
    }
    co_return tl::expected<void, std::error_code>{};
}

task<void> websocket_runtime_core::detach_and_drain_writes() {
    require_current_worker();
    join_operations_.seal();
    close_operations_.seal();
    if (facade_) {
        facade_->lane_.scope().seal();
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
    const bool has_active_io = reading_ || write_lane_.write_in_progress();
    abort_transport(websocket_termination::aborted, has_active_io ? transport_abort_mode::force : transport_abort_mode::follow_protocol);
    while (has_operations_to_drain()) {
        if (reading_) {
            co_await reader_done_signal_.wait();
        } else {
            co_await write_lane_.wait();
        }
    }
    co_await background_tasks_.join();
    co_await close_operations_.close_and_join();
    if (facade_) {
        auto facade = std::exchange(facade_, nullptr);
        co_await facade->lane_.scope().close_and_join();
    }
}

bool websocket_runtime_core::accept_submitted_frame(websocket_frame_submit_status status) {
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

task<void> websocket_runtime_core::flush_protocol_output_now() {
    struct flush_abort_guard final {
        websocket_runtime_core* connection_;
        websocket_termination cause_{websocket_termination::aborted};
        ~flush_abort_guard() noexcept {
            if (connection_ != nullptr) {
                connection_->abort_transport(cause_, transport_abort_mode::force);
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
            std::size_t transferred = 0;
            if (is_native) {
                // The server write_timeout_ bounds a native write stalled by a
                // peer that stopped reading, whatever the reader's phase. An
                // HTTP/2-adapted stream is bounded by its session's writer.
                std::optional<connection_scanner::entry::write_scope> write_stall_clock;
                if (scanner_entry_ != nullptr) {
                    write_stall_clock.emplace(*scanner_entry_);
                }
                const auto write_result = co_await worker_io_awaiter([this, buffers = std::array{asio::buffer(plan.frame_text().data(), plan.frame_text().size()), asio::buffer(plan.borrowed_payload_text().data(), plan.borrowed_payload_text().size())}](duplex_io_completion completion) {
                    transport_.start_write_buffers(buffers, completion);
                });
                ec = write_result.code();
                transferred = write_result.value();
                if (!ec && transferred != size) {
                    ec = std::make_error_code(std::errc::io_error);
                }
            } else {
                // Only this boundary maps the protocol disposition onto the
                // multiplexed transport's stream end.
                const auto end = disposition == websocket_transport_disposition::end_transport ? http_stream_end::end_stream : http_stream_end::keep_open;
                if (plan.borrowed_payload_text().empty()) {
                    ec = co_await transport_.write_bytes(plan.frame_text(), end);
                } else {
                    ec = co_await transport_.write_bytes(plan.frame_text(), http_stream_end::keep_open);
                    if (!ec) {
                        transferred = plan.frame_text().size();
                        ec = co_await transport_.write_bytes(plan.borrowed_payload_text(), end);
                    }
                }
            }
            if (ec) {
                // A failed composed write can still have sent a prefix. Account
                // for it before the guard discards the rest of this frame.
                if (transferred != 0 && protocol_.consume_output(transferred) == websocket_output_consume_status::out_of_range) {
                    std::terminate();
                }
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
        liveness_clock_.record_transfer(steady_stamp_ms());
        if (disposition == websocket_transport_disposition::end_transport) {
            protocol_.commit_transport_end();
            guard.connection_ = nullptr;
            co_return;
        }
    }
}

void websocket_runtime_core::abort_transport(websocket_termination cause, transport_abort_mode mode) noexcept {
    liveness_clock_.reset();
    const auto disposition = protocol_.abort(cause);
    if (mode == transport_abort_mode::force || disposition == websocket_abort_disposition::abort_transport) {
        close_stream();
        write_lane_.notify();
    }
}

void websocket_runtime_core::close_stream() noexcept {
    if (!std::exchange(stream_closed_, true)) {
        transport_.abort();
    }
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
task<void> finish_websocket_session(websocket_runtime& session, std::exception_ptr exception, const connection_failure_sink& connection_failure, std::string_view remote_address) {
    connection_failure.invoke(remote_address, exception);
    try {
        const auto close_res = exception != nullptr ? co_await session.close({.code_ = websocket_close_status::internal_error, .reason_ = "internal server error"}) : co_await session.close();
        if (!close_res && !is_inbound_connection_end(close_res.error())) {
            connection_failure.invoke(remote_address, std::make_exception_ptr(inbound_transport_error(close_res.error(), "websocket close failed")));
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

websocket_runtime::websocket_runtime(duplex_byte_transport transport, const worker_ref& worker, websocket_runtime_options options) {
    if (!worker.is_current()) {
        throw std::logic_error("websocket session must be created on its worker");
    }
    try {
        core_ = std::make_unique<detail::websocket_runtime_core>(transport, worker, std::move(options));
    } catch (...) {
        transport.abort();
        throw;
    }
}

websocket_runtime::~websocket_runtime() = default;

websocket websocket_runtime::open() & {
    return websocket(core_->open());
}

task<tl::expected<void, std::error_code>> websocket_runtime::close(websocket_close_options options) & {
    core_->require_current_worker();
    return core_->attach_session_close(core_->close(options.code_, std::string(options.reason_.view())));
}

task<void> websocket_runtime::join() & {
    core_->require_current_worker();
    return core_->attach_session_join(detail::join_websocket_session(*core_));
}

}  // namespace ruvia
