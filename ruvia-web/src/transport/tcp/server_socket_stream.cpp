#include "transport/tcp/server_socket_stream.h"

#include <array>
#include <chrono>
#include <cstddef>
#include <utility>

#include <asio/bind_cancellation_slot.hpp>
#include <asio/bind_immediate_executor.hpp>
#include <asio/buffer.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/write.hpp>
#include <openssl/ssl.h>
#include <openssl/ssl3.h>

#include "ruvia/asio_bridge.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"
#include "server/connection/connection_scanner.h"

namespace ruvia::detail {
namespace {

// Total time allowed for a graceful close: flushing TLS close_notify and
// lingering for the peer's end of input together.
constexpr auto graceful_close_time = std::chrono::seconds(2);
// Peer input a lingering close discards before it stops waiting for the end.
constexpr std::size_t linger_input_bytes = std::size_t{4} * 1024 * 1024;
constexpr std::size_t linger_read_bytes = 4096;

// Keep the closing transport reachable by stop and bound the whole sequence.
// Expiry closes the socket, which ends a blocked write or lingering read; the
// owner closes TCP after the sequence completes either way.
class graceful_close_bounds final {
public:
    graceful_close_bounds(asio::ip::tcp::socket& socket, connection_scanner& scanner, const worker_ref& worker_value) :
        guard_(scanner, entry_, connection_transport::tcp(socket)) {
        entry_.set_phase(connection_scanner::phase::writing);
        armed_ = timer_.schedule(worker_value, deadline_after(graceful_close_time), [target = &socket](worker_timer_status outcome) noexcept {
            if (outcome == worker_timer_status::expired) {
                close_socket(*target);
            }
        });
    }

    graceful_close_bounds(const graceful_close_bounds&) = delete;
    graceful_close_bounds& operator=(const graceful_close_bounds&) = delete;

    // False when the worker timer queue is already stopping; the caller then
    // closes immediately instead of running an unbounded close.
    [[nodiscard]] bool armed() const noexcept {
        return armed_;
    }

private:
    connection_scanner::entry entry_;
    connection_scanner::guard guard_;
    worker_timer_registration timer_;
    bool armed_{false};
};

// RFC 9112 §9.6: half-close, then read until the peer's end of input. Any
// error -- including the bounds closing the socket -- ends the wait.
task<void> close_gracefully(asio::ip::tcp::socket& socket, server_tls_stream* tls, http_connection_close mode, connection_scanner& scanner, const worker_ref& worker_value) {
    const graceful_close_bounds bounds(socket, scanner, worker_value);
    if (!bounds.armed() || !socket.is_open()) {
        co_return;
    }
    if (tls != nullptr) {
#if defined(_WIN32)
        // RFC 9846 §6.1: send our alert, without waiting for the peer's.
        // Recording its alert as received makes SSL_shutdown finish after our
        // write; this terminal session never reads the TLS stream afterward.
        SSL* const ssl = tls->native_handle();
        const int state = SSL_get_shutdown(ssl);
        if ((state & SSL_SENT_SHUTDOWN) == 0) {
            SSL_set_shutdown(ssl, state | SSL_RECEIVED_SHUTDOWN);
            const auto completion = co_await async_asio([tls](auto handler) {
                tls->async_shutdown(std::move(handler));
            });
            if (completion.code()) {
                co_return;
            }
        }
#else
        if ((SSL_get_shutdown(tls->native_handle()) & SSL_SENT_SHUTDOWN) == 0) {
            const auto completion = co_await async_asio([tls](auto handler) {
                tls->async_shutdown(std::move(handler));
            });
            if (completion.code()) {
                co_return;
            }
        }
#endif
    }
    if (mode != http_connection_close::linger) {
        co_return;
    }
    shutdown_http_connection_send(socket);
    // Remaining input is discarded below TLS: the session never decrypts again.
    std::array<char, linger_read_bytes> discarded;
    for (std::size_t total = 0; total < linger_input_bytes;) {
        const auto completion = co_await async_asio<std::size_t>([&socket, &discarded](auto handler) {
            socket.async_read_some(asio::buffer(discarded), std::move(handler));
        });
        if (completion.code()) {
            co_return;
        }
        total += completion.value();
    }
}

template <typename buffers_type, typename condition_type>
void start_byte_stream_write_after(server_byte_stream& stream, buffers_type buffers, std::size_t written, server_byte_stream_completion completion, condition_type condition) {
    if (stream.is_tls()) {
        async_write_after(stream.tls(), buffers, written, completion, condition);
    } else {
        async_write_after(stream.plain(), buffers, written, completion, condition);
    }
}

}  // namespace

static_assert(server_tls_max_record_plaintext_bytes == static_cast<std::size_t>(SSL3_RT_MAX_PLAIN_LENGTH));

#if defined(_WIN32)
std::size_t server_tls_stream::pending_decrypted_bytes() noexcept {
    const int pending = SSL_pending(native_handle());
    return pending > 0 ? static_cast<std::size_t>(pending) : 0;
}

std::size_t server_tls_stream::read_pending_decrypted(std::span<char> buffer) noexcept {
    if (buffer.empty()) {
        return 0;
    }
    std::size_t bytes_read = 0;
    if (SSL_read_ex(native_handle(), buffer.data(), buffer.size(), &bytes_read) != 1) {
        return 0;
    }
    return bytes_read;
}
#endif

void server_byte_stream::async_read_some(std::span<char> buffer, server_byte_stream_completion completion, asio::cancellation_slot slot) {
    if (is_tls()) {
        tls().async_read_some(asio::buffer(buffer), asio::bind_cancellation_slot(slot, completion));
    } else {
        plain().async_read_some(asio::buffer(buffer), asio::bind_cancellation_slot(slot, completion));
    }
}

void server_byte_stream::async_write_some(asio::const_buffer buffer, server_byte_stream_completion completion) {
    if (is_tls()) {
        tls().async_write_some(buffer, completion);
    } else {
        plain().async_write_some(buffer, completion);
    }
}

void server_byte_stream::async_write(asio::const_buffer buffer, server_byte_stream_completion completion) {
    if (is_tls()) {
#if !defined(_WIN32)
        tls().async_write_all(std::array<asio::const_buffer, 1>{buffer}, 0, asio::bind_immediate_executor(tls().next_layer().immediate_executor(), completion));
#else
        asio::async_write(tls(), buffer, completion);
#endif
    } else {
        asio::async_write(plain(), buffer, completion);
    }
}

void server_byte_stream::async_write(std::span<const asio::const_buffer> buffers, server_byte_stream_completion completion) {
    if (is_tls()) {
#if !defined(_WIN32)
        tls().async_write_all_borrowed(buffers, 0, no_write_progress{}, asio::bind_immediate_executor(tls().next_layer().immediate_executor(), completion));
#else
        asio::async_write(tls(), buffers, completion);
#endif
    } else {
        asio::async_write(plain(), buffers, completion);
    }
}

void server_byte_stream::async_write_after(std::array<asio::const_buffer, 2> buffers, std::size_t written, server_byte_stream_completion completion) {
#if !defined(_WIN32)
    if (is_tls()) {
        tls().async_write_all(buffers, written, asio::bind_immediate_executor(tls().next_layer().immediate_executor(), completion));
        return;
    }
#endif
    start_byte_stream_write_after(*this, buffers, written, completion, asio::transfer_all());
}

void server_byte_stream::async_write_after(std::span<asio::const_buffer> buffers, std::size_t written, server_byte_stream_completion completion, function_ref<void(std::size_t) noexcept> progress) {
#if !defined(_WIN32)
    if (is_tls()) {
        tls().async_write_all_borrowed(std::span<const asio::const_buffer>(buffers.data(), buffers.size()), written, progress, asio::bind_immediate_executor(tls().next_layer().immediate_executor(), completion));
        return;
    }
#endif
    start_byte_stream_write_after(*this, buffers, written, completion, [progress](const std::error_code& error, std::size_t bytes) noexcept {
        progress(bytes);
        return asio::transfer_all()(error, bytes);
    });
}

task<void> linger_http_connection(asio::ip::tcp::socket& socket, connection_scanner& scanner, const worker_ref& worker_value) {
    return close_gracefully(socket, nullptr, http_connection_close::linger, scanner, worker_value);
}

task<void> close_http_connection_gracefully(server_tls_stream& stream, http_connection_close mode, connection_scanner& scanner, const worker_ref& worker_value) {
    return close_gracefully(stream.lowest_layer(), &stream, mode, scanner, worker_value);
}

}  // namespace ruvia::detail
