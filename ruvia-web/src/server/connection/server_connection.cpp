#include "ruvia/server_connection.h"

#include <cstddef>
#include <exception>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/cancellation_signal.hpp>
#include <asio/ip/tcp.hpp>

#include "realtime/http_tunnel_session.h"
#include "ruvia/byte_view.h"
#include "ruvia/capability_scope.h"
#include "ruvia/http_io_buffer.h"
#include "ruvia/operation_abort.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/server_observation.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "server/connection/connection_lifecycle.h"
#include "server/connection/connection_scanner.h"
#include "server/connection/inbound_buffer_ops.h"
#include "server/connection/worker_connections.h"
#include "server/server_options.h"
#include "transport/asio_ip_endpoint.h"
#include "transport/inbound_buffer.h"
#include "transport/tcp/duplex_byte_lane.h"
#include "transport/tcp/server_socket_stream.h"
#include "transport/tcp/transport_stream_end.h"

namespace ruvia::detail {

// The byte stream behind one server_connection: the accepted TCP socket, or
// the TLS stream whose writes leave through `tls_output`. Reads land in one
// buffer charged to the connection's inbound budget and reused for every
// read; each read and write that completes renews the scanner entry's
// activity, so idle_timeout_ measures time without I/O.
template <typename stream_type>
class server_connection_session final {
public:
    server_connection_session(stream_type& stream, tls_tunnel_output* tls_output, connection_scanner::entry& entry, inbound_buffer_account& inbound, const worker_ref& worker_value, const stop_token& stop_token_value, const server_connection_fields& fields) :
        transport_(stream, tls_output, &entry),
        entry_(entry),
        lifecycle_(fields.lifecycle_),
        read_reservation_(&inbound),
        lane_(worker_value),
        facade_(fields, stop_token_value, worker_value, this, &read_thunk, &write_thunk, &finish_thunk, &abort_thunk) {}
    server_connection_session(const server_connection_session&) = delete;
    server_connection_session& operator=(const server_connection_session&) = delete;

    [[nodiscard]] server_connection& connection() noexcept {
        return facade_;
    }
    [[nodiscard]] bool aborted() const noexcept {
        return lane_.aborted();
    }
    void abort() noexcept {
        lane_.mark_aborted();
        if (lifecycle_ != nullptr) {
            lifecycle_->set_reason(connection_close_reason::aborted);
        }
        transport_.abort();
    }
    // Expires the facade once the handler returned. An operation the handler
    // left running is aborted first, so the join cannot wait on the peer.
    [[nodiscard]] capability_scope::join_operation join() {
        return lane_.close_and_join(this, &abort_thunk_raw);
    }
    [[nodiscard]] bool send_ended() const noexcept {
        return lane_.send_ended();
    }
    void mark_send_ended() noexcept {
        lane_.mark_send_ended();
    }
    [[nodiscard]] task<void> end_send(operation_options operation) {
        auto interrupt = lane_.arm_write_interrupt(operation, this, &abort_thunk_raw, "server connection finish");
        const auto error = co_await transport_.write_bytes({}, http_stream_end::end_stream);
        interrupt.throw_if_interrupted();
        if (error) {
            throw inbound_transport_error(error, "server connection finish");
        }
    }

private:
    static constexpr const char* expired_message = "server connection has expired";
    static constexpr const char* send_ended_message = "server connection send direction has ended";
    static constexpr const char* lane_in_progress = "server connection operation already in progress on this direction";

    [[nodiscard]] task<std::optional<std::span<const std::byte>>> read_chunk(operation_options operation) {
        auto lease = lane_.claim_read(lane_in_progress);
        auto interrupt = lane_.arm_read_interrupt(operation, "server connection read");
        if (lane_.receive_ended()) {
            co_return std::nullopt;
        }
        read_buffer_.clear();
        if (!(co_await transport_.read_more(read_buffer_, duplex_byte_lane::make_read_check(interrupt), lane_.read_cancellation_slot(), &read_reservation_))) {
            lane_.mark_receive_ended();
            if (lifecycle_ != nullptr) {
                lifecycle_->set_reason(connection_close_reason::peer_eof);
            }
            co_return std::nullopt;
        }
        entry_.touch();
        co_return read_buffer_.bytes();
    }

    [[nodiscard]] task<void> write_chunk(outbound_bytes bytes, operation_options operation) {
        auto lease = lane_.claim_write(lane_in_progress);
        lane_.require_send_open(send_ended_message);
        auto interrupt = lane_.arm_write_interrupt(operation, this, &abort_thunk_raw, "server connection write");
        const auto error = co_await transport_.write_bytes(bytes.text(), http_stream_end::keep_open);
        interrupt.throw_if_interrupted();
        if (error) {
            throw inbound_transport_error(error, "server connection write");
        }
    }

    [[nodiscard]] task<void> finish_output(operation_options operation) {
        auto lease = lane_.claim_write(lane_in_progress);
        if (!lane_.send_ended()) {
            co_await end_send(std::move(operation));
            lane_.mark_send_ended();
        }
    }

    static task<std::optional<std::span<const std::byte>>> read_thunk(void* raw, operation_options operation) {
        auto& owner = *static_cast<server_connection_session*>(raw);
        owner.lane_.require_active(expired_message);
        return owner.lane_.attach(owner.read_chunk(std::move(operation)));
    }
    static task<void> write_thunk(void* raw, outbound_bytes&& bytes, operation_options operation) {
        auto& owner = *static_cast<server_connection_session*>(raw);
        owner.lane_.require_active(expired_message);
        owner.lane_.require_send_open(send_ended_message);
        return owner.lane_.attach(owner.write_chunk(std::move(bytes), std::move(operation)));
    }
    static task<void> finish_thunk(void* raw, operation_options operation) {
        auto& owner = *static_cast<server_connection_session*>(raw);
        owner.lane_.require_active(expired_message);
        return owner.lane_.attach(owner.finish_output(std::move(operation)));
    }
    static void abort_thunk_raw(void* raw) noexcept {
        static_cast<server_connection_session*>(raw)->abort();
    }
    static void abort_thunk(void* raw) noexcept {
        auto& owner = *static_cast<server_connection_session*>(raw);
        owner.lane_.abort_if_active(raw, &abort_thunk_raw);
    }

    http_socket_tunnel_transport<stream_type> transport_;
    connection_scanner::entry& entry_;
    connection_lifecycle* lifecycle_;
    http_io_buffer read_buffer_;
    inbound_buffer_reservation read_reservation_;
    duplex_byte_lane lane_;
    server_connection facade_;
};

}  // namespace ruvia::detail

namespace ruvia {

server_connection::server_connection(const detail::server_connection_fields& fields, const ::ruvia::stop_token& stop_token_value, const worker_ref& worker_value, void* target, read_type read, write_type write, finish_type finish_value, abort_type abort_value) noexcept :
    endpoints_(fields.endpoints_),
    worker_(worker_value),
    target_(target),
    read_(read),
    write_(write),
    finish_(finish_value),
    abort_(abort_value),
    tls_(fields.tls_),
    stop_token_(stop_token_value),
    state_(fields.state_) {}

task<std::optional<std::span<const std::byte>>> server_connection::read(operation_options operation) & {
    return read_(target_, std::move(operation));
}

task<std::optional<std::string_view>> server_connection::read_text(operation_options operation) & {
    return detail::read_text_chunk(read(std::move(operation)));
}

task<void> server_connection::write(outbound_bytes bytes, operation_options operation) & {
    return write_(target_, std::move(bytes), std::move(operation));
}

task<void> server_connection::finish(operation_options operation) & {
    return finish_(target_, std::move(operation));
}

void server_connection::abort() & noexcept {
    abort_(target_);
}

}  // namespace ruvia

namespace ruvia::detail {

// The handler owns the connection until its task completes; the connection
// then ends here, so a handler never has to close it itself. The TLS ciphertext
// writer outlives the session that writes through it and is joined on every
// exit.
template <typename stream_type>
task<void> worker_connections::serve_connection(stream_type& stream, tcp_socket_type& socket, server_connection_fields fields) {
    // A stopping worker has already closed the connection.
    if (!http_server_worker_running(state_) || !socket.is_open()) {
        co_return;
    }
    std::optional<connection_scanner::entry> fallback_scanner_entry;
    auto& scanner_entry = fields.lifecycle_ != nullptr ? fields.lifecycle_->scanner_entry() : fallback_scanner_entry.emplace();
    connection_scanner::guard scanner_guard(scanner_, scanner_entry, connection_transport::tcp(socket));
    std::optional<inbound_buffer_account> fallback_buffers;
    auto& connection_buffers = (fields.lifecycle_ != nullptr && fields.lifecycle_->inbound_buffers() != nullptr)
        ? *fields.lifecycle_->inbound_buffers()
        : fallback_buffers.emplace(*options_.inbound_budget_, options_.server_.max_inbound_buffer_bytes_per_connection_);
    const adopted_prefix_account_scope prefix_scope(stream, connection_buffers);
    std::optional<tls_tunnel_output> tls_output;
#if defined(_WIN32)
    if constexpr (requires { stream.next_layer(); }) {
        tls_output.emplace(*stream.native_handle(), socket, worker_, fields.lifecycle_);
        tls_output->start();
    }
#endif
    std::exception_ptr failure;
    {
        server_connection_session<stream_type> session(stream, tls_output.has_value() ? &*tls_output : nullptr, scanner_entry, connection_buffers, worker_, stop_token_, fields);
        try {
            co_await options_.connection_(session.connection());
        } catch (...) {
            failure = std::current_exception();
            if (fields.lifecycle_ != nullptr) {
                fields.lifecycle_->note_exception(failure);
            }
        }
        if (failure != nullptr) {
            session.abort();
        }
        co_await session.join();
        // A worker stop keeps the immediate close.
        if (failure == nullptr && !session.aborted() && !stop_token_.stop_requested() && !session.send_ended()) {
            try {
                session.mark_send_ended();
                co_await session.end_send({});
            } catch (...) {
                failure = std::current_exception();
                if (fields.lifecycle_ != nullptr) {
                    fields.lifecycle_->note_exception(failure);
                }
            }
        }
    }
    if (tls_output.has_value()) {
        if (failure != nullptr) {
            tls_output->abort();
        }
        co_await tls_output->join();
    }
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

template task<void> worker_connections::serve_connection<inbound_socket_stream>(inbound_socket_stream&, tcp_socket_type&, server_connection_fields);
template task<void> worker_connections::serve_connection<server_tls_stream>(server_tls_stream&, tcp_socket_type&, server_connection_fields);

connection_count::idle_waiter::~idle_waiter() {
    wait_.reset_stop();
    const std::lock_guard lock(count_->mutex_);
    if (wait_.completion().unconsumed_after_suspend()) {
        std::terminate();
    }
    if (previous_ != nullptr) {
        unlink();
    }
}

bool connection_count::idle_waiter::await_ready() {
    wait_.bounds().start(caller_, "connection wait must run on its caller worker");
    const std::lock_guard lock(count_->mutex_);
    if (count_->active() == 0) {
        (void)wait_.completion().complete(wait_result<void>::from_value());
        return true;
    }
    if (const auto ended = wait_.bounds().ended()) {
        (void)wait_.completion().complete(wait_result<void>::from_status(*ended));
        return true;
    }
    if (!caller_.accepting()) {
        (void)wait_.completion().complete(wait_result<void>::from_status(wait_status::worker_stopping));
        return true;
    }
    previous_ = &count_->waiters_;
    next_ = count_->waiters_;
    if (next_ != nullptr) {
        next_->previous_ = &next_;
    }
    count_->waiters_ = this;
    return false;
}

bool connection_count::idle_waiter::await_suspend(std::coroutine_handle<> continuation) {
    return suspend_bounded_wait<idle_waiter, &idle_waiter::on_end>(
        wait_,
        *this,
        continuation,
        bounded_wait_arm_mode::regular,
        [this](std::coroutine_handle<>) -> bool {
        const std::lock_guard lock(count_->mutex_);
        if (previous_ != nullptr) {
            unlink();
            throw;
        }
        return false;
    },
        [this](bool armed, auto&& suspend_here) noexcept -> bool {
        const std::lock_guard lock(count_->mutex_);
        if (!armed && previous_ != nullptr) {
            unlink();
            (void)wait_.completion().complete(wait_result<void>::from_status(wait_status::worker_stopping));
        }
        const bool still_bounded = previous_ != nullptr;
        suspend_here();
        return still_bounded;
    });
}

wait_result<void> connection_count::idle_waiter::await_resume() noexcept {
    wait_.reset_stop();
    return wait_.completion().take_value();
}

void connection_count::idle_waiter::unlink() noexcept {
    *previous_ = next_;
    if (next_ != nullptr) {
        next_->previous_ = previous_;
    }
    previous_ = nullptr;
    next_ = nullptr;
}

void connection_count::idle_waiter::on_end(wait_status status) noexcept {
    bool should_wake = false;
    {
        const std::lock_guard lock(count_->mutex_);
        if (previous_ != nullptr) {
            unlink();
            should_wake = wait_.completion().complete(wait_result<void>::from_status(status));
        }
    }
    if (should_wake) {
        wait_.wake(caller_);
    }
}

void inbound_append(std::string& target, inbound_buffer_reservation& reservation, std::string_view bytes) {
    if (bytes.empty()) {
        return;
    }
    if (bytes.size() > target.max_size() - target.size()) {
        throw std::length_error("inbound buffer length overflow");
    }
    const auto needed = target.size() + bytes.size();
    if (needed > target.capacity()) {
        const auto heap = inbound_string_heap_bytes(target);
        const auto doubled = heap > target.max_size() / 2 ? target.max_size() : heap * 2;
        grow_inbound_string(target, reservation, (std::max)(needed, doubled), [bytes](std::string& replacement) {
            replacement.append(bytes);
        });
    } else {
        target.append(bytes);
    }
}

void inbound_append_bytes(std::vector<std::byte>& target, inbound_buffer_reservation& reservation, byte_view bytes) {
    if (bytes.empty()) {
        return;
    }
    if (bytes.size() > target.max_size() - target.size()) {
        throw std::length_error("inbound buffer length overflow");
    }
    const auto needed = target.size() + bytes.size();
    if (needed <= target.capacity()) {
        target.insert(target.end(), bytes.begin(), bytes.end());
        return;
    }
    const auto previous = reservation.bytes();
    const auto current_capacity = target.capacity();
    const auto doubled = current_capacity > target.max_size() / 2 ? target.max_size() : current_capacity * 2;
    const auto capacity = (std::max)(needed, doubled);
    const auto peak = capacity > (std::numeric_limits<std::size_t>::max)() - previous ? (std::numeric_limits<std::size_t>::max)() : previous + capacity;
    if (peak > previous) {
        reservation.resize_to(peak);
    }
    try {
        std::vector<std::byte> replacement;
        replacement.reserve(capacity);
        replacement.insert(replacement.end(), target.begin(), target.end());
        replacement.insert(replacement.end(), bytes.begin(), bytes.end());
        const auto final_capacity = replacement.capacity();
        if (final_capacity > reservation.bytes()) {
            reservation.resize_to(final_capacity);
        }
        target.swap(replacement);
        std::vector<std::byte>{}.swap(replacement);
        reservation.shrink_to(final_capacity);
    } catch (...) {
        reservation.shrink_to(previous);
        throw;
    }
}

}  // namespace ruvia::detail
