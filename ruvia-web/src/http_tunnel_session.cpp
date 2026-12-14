#include "http_tunnel_session.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <memory>
#include <new>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/cancellation_signal.hpp>
#include <asio/write.hpp>
#include <openssl/bio.h>
#include <openssl/err.h>
#include <openssl/ssl.h>

#include "connection_lifecycle.h"
#include "connection_scanner.h"
#include "inbound_buffer_ops.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/byte_view.h"
#include "ruvia/duplex_byte_transport.h"
#include "ruvia/inbound_buffer.h"
#include "ruvia/operation_interrupt.h"
#include "ruvia/operation_scope.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/server_observation.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "server_options.h"
#include "transport_stream_end.h"

namespace ruvia::detail {
namespace {

constexpr const char* tunnel_lane_in_progress = "HTTP tunnel operation already in progress on this direction";

void throw_if_tunnel_interrupted(void* raw) {
    static_cast<operation_interrupt*>(raw)->throw_if_interrupted();
}

}  // namespace

BIO_METHOD* tls_tunnel_output::bio_method() {
    static const std::unique_ptr<BIO_METHOD, decltype(&BIO_meth_free)> method = [] {
        std::unique_ptr<BIO_METHOD, decltype(&BIO_meth_free)> value(BIO_meth_new(BIO_get_new_index() | BIO_TYPE_SOURCE_SINK, "Ruvia TLS tunnel output"), &BIO_meth_free);
        if (!value || BIO_meth_set_create(value.get(), &create_bio) != 1 || BIO_meth_set_destroy(value.get(), &destroy_bio) != 1 || BIO_meth_set_write_ex(value.get(), &write_bio) != 1 || BIO_meth_set_ctrl(value.get(), &control_bio) != 1) {
            throw std::bad_alloc();
        }
        return value;
    }();
    return method.get();
}

tls_tunnel_output::tls_tunnel_output(SSL& ssl, asio::ip::tcp::socket& socket, const worker_ref& worker_value, connection_lifecycle* lifecycle) :
    ssl_(ssl),
    socket_(socket),
    worker_(worker_value),
    lifecycle_(lifecycle),
    available_(worker_value),
    flushed_(worker_value),
    tasks_(worker_value) {
    if (!worker_.is_current()) {
        std::terminate();
    }
    if (!SSL_is_init_finished(&ssl_)) {
        throw std::logic_error("TLS tunnel output requires an established TLS connection");
    }
    // Application writes are flushed in 4 KiB pieces. Space also covers TLS
    // control output generated from one buffered input record while a write waits.
    bytes_.resize(64 * 1024);
    auto bio = std::unique_ptr<BIO, decltype(&BIO_free)>(BIO_new(bio_method()), &BIO_free);
    if (!bio) {
        throw std::bad_alloc();
    }
    previous_ = SSL_get_wbio(&ssl_);
    if (previous_ == nullptr || BIO_up_ref(previous_) != 1) {
        previous_ = nullptr;
        throw std::bad_alloc();
    }
    BIO_set_data(bio.get(), this);
    SSL_set0_wbio(&ssl_, bio.release());
}

tls_tunnel_output::~tls_tunnel_output() {
    if (!worker_.is_current() || tasks_.size() != 0) {
        std::terminate();
    }
    SSL_set0_wbio(&ssl_, previous_);
}

void tls_tunnel_output::start() {
    if (!worker_.is_current() || started_) {
        std::terminate();
    }
    tasks_.spawn(run_writer());
    started_ = true;
}

int tls_tunnel_output::create_bio(BIO* bio) noexcept {
    BIO_set_init(bio, 1);
    BIO_set_data(bio, nullptr);
    return 1;
}
int tls_tunnel_output::destroy_bio(BIO* bio) noexcept {
    BIO_set_data(bio, nullptr);
    BIO_set_init(bio, 0);
    return 1;
}
int tls_tunnel_output::write_bio(BIO* bio, const char* bytes_value, std::size_t size, std::size_t* written) noexcept {
    *written = 0;
    auto& output = *static_cast<tls_tunnel_output*>(BIO_get_data(bio));
    if (!output.worker_.is_current()) {
        std::terminate();
    }
    BIO_clear_retry_flags(bio);
    if (size == 0) {
        return 1;
    }
    const auto count = size;
    if (output.error_ || output.stopping_ || count > output.bytes_.size() - output.size_) {
        output.fail(std::make_error_code(std::errc::no_buffer_space));
        return 0;
    }
    const auto tail = (output.head_ + output.size_) % output.bytes_.size();
    const auto first = (std::min)(count, output.bytes_.size() - tail);
    std::memcpy(output.bytes_.data() + tail, bytes_value, first);
    std::memcpy(output.bytes_.data(), bytes_value + first, count - first);
    output.size_ += count;
    output.available_.notify();
    *written = size;
    return 1;
}
long tls_tunnel_output::control_bio(BIO*, int command, long, void*) noexcept {
    return command == BIO_CTRL_FLUSH ? 1 : 0;
}
void tls_tunnel_output::fail(std::error_code error) noexcept {
    if (!error_) {
        if (lifecycle_ != nullptr) {
            lifecycle_->note_error(error);
        }
        error_ = error;
    }
    close_socket(socket_);
    available_.notify();
    flushed_.notify();
}
void tls_tunnel_output::abort() noexcept {
    if (!worker_.is_current()) {
        std::terminate();
    }
    fail(std::make_error_code(std::errc::operation_canceled));
}
task<void> tls_tunnel_output::run_writer() {
    try {
        for (;;) {
            if (error_) {
                co_return;
            }
            if (size_ == 0) {
                flushed_.notify();
                if (stopping_) {
                    co_return;
                }
                co_await available_.wait();
                continue;
            }
            const auto count = (std::min)(size_, bytes_.size() - head_);
            const auto result_value = co_await async_asio<std::size_t>([this, count](auto handler) {
                asio::async_write(socket_, asio::buffer(bytes_.data() + head_, count), std::move(handler));
            });
            if (lifecycle_ != nullptr) {
                lifecycle_->note_write(result_value.value());
            }
            if (result_value.code()) {
                fail(result_value.code());
                co_return;
            }
            head_ = (head_ + result_value.value()) % bytes_.size();
            size_ -= result_value.value();
            flushed_.notify();
        }
    } catch (...) {
        fail(std::make_error_code(std::errc::io_error));
        throw;
    }
}
task<std::error_code> tls_tunnel_output::flush() {
    return flush(http_stream_end::keep_open);
}
task<std::error_code> tls_tunnel_output::finish() {
    return flush(http_stream_end::end_stream);
}
task<std::error_code> tls_tunnel_output::flush(http_stream_end end) {
    if (!worker_.is_current() || !started_) {
        std::terminate();
    }
    if (error_) {
        co_return error_;
    }
    if (end == http_stream_end::end_stream && !send_ended_) {
        ERR_clear_error();
        const auto result_value = SSL_shutdown(&ssl_);
        if (result_value < 0) {
            const auto code = ERR_get_error();
            ERR_clear_error();
            fail(code == 0 ? std::make_error_code(std::errc::protocol_error) : std::error_code(static_cast<int>(code), asio::error::get_ssl_category()));
            co_return error_;
        }
        send_ended_ = true;
    }
    while (!error_ && size_ != 0) {
        co_await flushed_.wait();
    }
    co_return error_;
}
task_scope::join_operation tls_tunnel_output::join() {
    stopping_ = true;
    available_.notify();
    return tasks_.join();
}

// A write in flight is not idle: the transport's write timeouts bound it.
// Its end renews the idle clock.
class http_tunnel_session_core::write_activity final {
public:
    explicit write_activity(http_tunnel_session_core& owner) noexcept :
        owner_(owner) {
        ++owner_.writes_in_flight_;
    }
    ~write_activity() {
        --owner_.writes_in_flight_;
        owner_.last_transfer_ms_ = steady_stamp_ms();
    }
    write_activity(const write_activity&) = delete;
    write_activity& operator=(const write_activity&) = delete;

private:
    http_tunnel_session_core& owner_;
};

http_tunnel_session_core::http_tunnel_session_core(duplex_byte_transport transport, const worker_ref& worker_value, inbound_buffer_account* inbound, std::string_view pending) :
    transport_(transport),
    worker_(worker_value),
    read_reservation_(inbound),
    pending_reservation_(inbound),
    delivered_reservation_(inbound),
    operations_(worker_value) {
    if (!pending.empty()) {
        try {
            inbound_append(pending_, pending_reservation_, pending);
        } catch (...) {
            transport_.abort();
            throw;
        }
    }
}

void http_tunnel_session_core::abort(duplex_abort_mode mode) noexcept {
    aborted_ = true;
    transport_.abort(mode);
}

task<void> http_tunnel_session_core::finish(operation_options operation) {
    if (!ended_) {
        operation_interrupt interrupt(interrupts_, worker_, operation, this, &abort_thunk_default, "HTTP tunnel finish");
        const write_activity activity(*this);
        const auto error = co_await transport_.write_bytes({}, http_stream_end::end_stream);
        interrupt.throw_if_interrupted();
        if (error) {
            throw inbound_transport_error(error, "HTTP tunnel finish");
        }
        ended_ = true;
    }
}

void http_tunnel_session_core::watch_idle(connection_scanner::entry& scanner, std::optional<timeout_duration> timeout) noexcept {
    if (timeout.has_value()) {
        idle_timeout_ms_ = ceil_milliseconds(timeout->value()).count();
        scanner.register_periodic_check(idle_check_, this, &idle_tick);
    }
}

task<void> http_tunnel_session_core::drain() {
    inbound_discard(delivered_, delivered_reservation_);
    while (!receive_ended_) {
        receive_ended_ = !(co_await read_some());
    }
}

operation_scope::join_operation http_tunnel_session_core::join() {
    if (read_active_ || write_active_) {
        abort();
    }
    return operations_.close_and_join();
}

void http_tunnel_session_core::idle_tick(void* raw, std::int64_t now) noexcept {
    auto& self = *static_cast<http_tunnel_session_core*>(raw);
    if (!self.aborted_ && self.writes_in_flight_ == 0 && now - self.last_transfer_ms_ >= self.idle_timeout_ms_) {
        self.abort();
    }
}

void http_tunnel_session_core::wake_read(void* raw) noexcept {
    static_cast<asio::cancellation_signal*>(raw)->emit(asio::cancellation_type::terminal);
}

void http_tunnel_session_core::abort_thunk_default(void* raw) noexcept {
    static_cast<http_tunnel_session_core*>(raw)->abort();
}

void http_tunnel_session_core::require_active() const {
    if (!worker_.is_current()) {
        std::terminate();
    }
    if (!operations_.active()) {
        throw std::logic_error("HTTP tunnel session has expired");
    }
}

task<std::optional<std::span<const std::byte>>> http_tunnel_session_core::read_thunk(void* raw, operation_options operation) {
    auto& owner_value = *static_cast<http_tunnel_session_core*>(raw);
    owner_value.require_active();
    return owner_value.operations_.attach(owner_value.read_chunk(std::move(operation)));
}

task<void> http_tunnel_session_core::write_thunk(void* raw, outbound_bytes&& bytes_value, operation_options operation) {
    auto& owner_value = *static_cast<http_tunnel_session_core*>(raw);
    owner_value.require_active();
    if (owner_value.ended_) {
        throw std::logic_error("HTTP tunnel send direction has ended");
    }
    return owner_value.operations_.attach(owner_value.write_chunk(std::move(bytes_value), std::move(operation)));
}

task<void> http_tunnel_session_core::finish_thunk(void* raw, operation_options operation) {
    auto& owner_value = *static_cast<http_tunnel_session_core*>(raw);
    owner_value.require_active();
    return owner_value.operations_.attach(owner_value.finish_output(std::move(operation)));
}

void http_tunnel_session_core::abort_thunk(void* raw, bool malformed) noexcept {
    auto& owner_value = *static_cast<http_tunnel_session_core*>(raw);
    if (!owner_value.worker_.is_current()) {
        std::terminate();
    }
    if (owner_value.operations_.active()) {
        owner_value.abort(malformed ? duplex_abort_mode::malformed_payload : duplex_abort_mode::normal);
    }
}

task<std::optional<http_tunnel_input>> http_tunnel_session_core::read_datagram_thunk(void* raw, operation_options operation) {
    auto& owner_value = *static_cast<http_tunnel_session_core*>(raw);
    owner_value.require_active();
    return owner_value.operations_.attach(owner_value.read_datagram(std::move(operation)));
}

task<bool> http_tunnel_session_core::write_datagram_thunk(void* raw, std::string_view bytes, operation_options operation) {
    auto& owner_value = *static_cast<http_tunnel_session_core*>(raw);
    owner_value.require_active();
    return owner_value.operations_.attach(owner_value.write_datagram(bytes, std::move(operation)));
}

task<bool> http_tunnel_session_core::read_some() {
    if (!pending_.empty()) {
        inbound_discard(pending_, pending_reservation_);
        co_return true;
    }
    read_buffer_.clear();
    const bool more = co_await transport_.read_more(read_buffer_, duplex_read_check{}, asio::cancellation_slot{}, &read_reservation_);
    last_transfer_ms_ = steady_stamp_ms();
    co_return more;
}

// The returned view borrows delivered_ (preread input) or read_buffer_
// until the next read starts; an empty chunk is never returned.
task<std::optional<std::span<const std::byte>>> http_tunnel_session_core::read_chunk(operation_options operation) {
    auto lease = acquire_operation_lane(read_active_, tunnel_lane_in_progress);
    inbound_discard(delivered_, delivered_reservation_);
    operation_interrupt interrupt(interrupts_, worker_, operation, &read_cancellation_, &wake_read, "HTTP tunnel read");
    if (!pending_.empty()) {
        delivered_reservation_.swap(pending_reservation_);
        delivered_ = std::exchange(pending_, std::string{});
        co_return as_bytes(std::string_view(delivered_));
    }
    while (!receive_ended_) {
        interrupt.throw_if_interrupted();
        read_buffer_.clear();
        const bool has_more = co_await transport_.read_more(read_buffer_, duplex_read_check{&interrupt, &throw_if_tunnel_interrupted}, read_cancellation_.slot(), &read_reservation_);
        last_transfer_ms_ = steady_stamp_ms();
        if (!has_more) {
            receive_ended_ = true;
        } else if (!read_buffer_.empty()) {
            co_return read_buffer_.bytes();
        }
    }
    co_return std::nullopt;
}

task<void> http_tunnel_session_core::write_chunk(outbound_bytes bytes_value, operation_options operation) {
    auto lease = acquire_operation_lane(write_active_, tunnel_lane_in_progress);
    if (ended_) {
        throw std::logic_error("HTTP tunnel send direction has ended");
    }
    operation_interrupt interrupt(interrupts_, worker_, operation, this, &abort_thunk_default, "HTTP tunnel write");
    const write_activity activity(*this);
    const auto error = co_await transport_.write_bytes(bytes_value.text(), http_stream_end::keep_open);
    interrupt.throw_if_interrupted();
    if (error) {
        throw inbound_transport_error(error, "HTTP tunnel write");
    }
}

task<void> http_tunnel_session_core::finish_output(operation_options operation) {
    auto lease = acquire_operation_lane(write_active_, tunnel_lane_in_progress);
    co_await finish(std::move(operation));
}

task<std::optional<http_tunnel_input>> http_tunnel_session_core::read_datagram(operation_options operation) {
    auto lease = acquire_operation_lane(read_active_, tunnel_lane_in_progress);
    inbound_discard(delivered_, delivered_reservation_);
    operation_interrupt interrupt(interrupts_, worker_, operation, &read_cancellation_, &wake_read, "HTTP tunnel read");
    if (!pending_.empty()) {
        pending_reservation_.clear();
        co_return http_tunnel_input{std::exchange(pending_, std::string{}), false};
    }
    if (receive_ended_) {
        co_return std::nullopt;
    }
    auto input = co_await transport_.read_datagram(duplex_read_check{&interrupt, &throw_if_tunnel_interrupted}, read_cancellation_.slot());
    last_transfer_ms_ = steady_stamp_ms();
    if (!input) {
        receive_ended_ = true;
    }
    co_return input;
}

task<bool> http_tunnel_session_core::write_datagram(std::string_view bytes, operation_options operation) {
    auto lease = acquire_operation_lane(write_active_, tunnel_lane_in_progress);
    if (ended_) {
        throw std::logic_error("HTTP tunnel send direction has ended");
    }
    operation_interrupt interrupt(interrupts_, worker_, operation, this, &abort_thunk_default, "HTTP tunnel write");
    const write_activity activity(*this);
    try {
        const bool sent = co_await transport_.write_datagram(bytes);
        interrupt.throw_if_interrupted();
        co_return sent;
    } catch (...) {
        interrupt.throw_if_interrupted();
        throw;
    }
}

task<void> finish_tunnel_session(http_tunnel_session_core& session_value, std::exception_ptr failure, const connection_failure_sink& sink_value, std::string_view remote, connection_scanner::entry& scanner, timeout_duration timeout) {
    if (failure != nullptr) {
        session_value.abort();
    }
    co_await session_value.join();
    if (failure == nullptr && !session_value.aborted()) {
        struct drain_deadline final {
            http_tunnel_session_core& session_;
            std::int64_t deadline_;
            connection_scanner::periodic_check_registration registration_;
            static void tick(void* raw, std::int64_t now) noexcept {
                auto& self = *static_cast<drain_deadline*>(raw);
                if (now >= self.deadline_) {
                    self.session_.abort();
                }
            }
        } deadline{session_value, steady_deadline_ms(steady_stamp_ms(), timeout.value()), {}};
        scanner.register_periodic_check(deadline.registration_, &deadline, &drain_deadline::tick);
        try {
            co_await session_value.finish();
            co_await session_value.drain();
        } catch (...) {
            sink_value.invoke(remote, std::current_exception());
            session_value.abort();
        }
    }
    if (failure != nullptr) {
        std::rethrow_exception(failure);
    }
}

}  // namespace ruvia::detail
