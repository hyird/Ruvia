#pragma once

#include <array>
#include <chrono>
#include <cstddef>
#include <exception>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>

struct redisReader;

#include <asio/io_context.hpp>
#include <asio/ssl/context.hpp>

#include "redis/command/redis_codec.h"
#include "redis/connection/redis_config_storage.h"
#include "ruvia/operation_options.h"
#include "ruvia/redis_value.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "transport/retained_io_access.h"
#include "transport/tcp/client_tcp_transport.h"

namespace ruvia::detail {

struct redis_reader_deleter final {
    void operator()(redisReader* reader) const noexcept;
};

inline constexpr std::size_t redis_read_buffer_bytes = 8192;
// Serialized request capacity retained after a write's transport borrow ends.
// Larger buffers are released, including on failure.
inline constexpr std::size_t redis_retained_write_buffer_bytes = std::size_t{64} * 1024;

// A credential request (AUTH) is wiped from the write buffer once written, so
// the retained buffer never holds a password after the write completes.
enum class redis_request_content : bool {
    ordinary,
    credential,
};

// One Redis connection: the shared outbound transport plus the RESP request
// and reply buffers. Pool slots and subscriptions each own one. Address-stable:
// the transport's pending I/O and timers and the reader's object functions
// borrow it. The owner serializes requests into write_buffer(), sends them
// with write_request() and reads replies one at a time; a subscription keeps
// reading pushed replies without writing.
//
// Every failed transport result is mapped to redis_error here. An owner
// abort (cancelled or closing) is recorded on the transport and checked
// after each wait, so cancellation and shutdown never surface as I/O errors;
// an aborted result without an owner reason is an expired deadline.
class redis_connection final {
public:
    redis_connection(asio::io_context& io_context, asio::ssl::context& tls_context, const worker_ref& worker_value, const redis_config_storage& config, client_wire_counters& counters);
    redis_connection(asio::io_context&, asio::ssl::context&, worker_ref&&, const redis_config_storage&, client_wire_counters&) = delete;
    redis_connection(asio::io_context&, asio::ssl::context&, const worker_ref&&, const redis_config_storage&, client_wire_counters&) = delete;
    redis_connection(asio::io_context&, asio::ssl::context&, const worker_ref&, redis_config_storage&&, client_wire_counters&) = delete;
    redis_connection(asio::io_context&, asio::ssl::context&, const worker_ref&, const redis_config_storage&&, client_wire_counters&) = delete;
    ~redis_connection();

    redis_connection(const redis_connection&) = delete;
    redis_connection& operator=(const redis_connection&) = delete;

    class request_buffer_guard final {
    public:
        request_buffer_guard(std::string& buffer, redis_request_content content) noexcept :
            buffer_(buffer),
            content_(content) {}
        request_buffer_guard(const request_buffer_guard&) = delete;
        request_buffer_guard& operator=(const request_buffer_guard&) = delete;
        ~request_buffer_guard() noexcept;

    private:
        std::string& buffer_;
        redis_request_content content_;
    };

    [[nodiscard]] bool connected() const noexcept {
        return connected_;
    }
    [[nodiscard]] bool reply_in_progress() const noexcept {
        return reply_in_progress_;
    }
    void detach_direct_sink() noexcept {
        if (reply_builder_.has_value()) {
            reply_builder_->detach_direct_sink();
        }
    }
    [[nodiscard]] bool reusable_idle() noexcept;
    // A pinned transaction cannot reconnect between exchanges.
    void require_idle();
    void retain_dns_during_shutdown() noexcept {
        client_transport_retained_io_access::enable_during_shutdown(transport_);
    }

    // Connects when closed. A connected connection whose peer closed it or
    // sent unsolicited bytes would desynchronize the next reply, so it is
    // replaced. The optional operation deadline bounds establishment together
    // with connect_timeout; AUTH, HELLO and SELECT replies also honor command_timeout.
    task<void> connect(const operation_deadline* operation_timeout_value, std::optional<timeout_duration> command_timeout);
    // Serialized request storage: append RESP commands, then write_request().
    [[nodiscard]] std::string& write_buffer() noexcept {
        return write_buffer_;
    }
    [[nodiscard]] task<client_transport_result> start_transport_write(const operation_deadline& timeout) {
        return transport_.write(write_buffer_, timeout);
    }
    void finish_transport_write(const client_transport_result& written) const;
    // Sends and releases an ordinary serialized request.
    task<void> write_request(const operation_deadline& timeout);
    // Consumes one already-buffered complete reply without suspending, or
    // returns std::nullopt when more socket bytes are needed.
    [[nodiscard]] std::optional<redis_value> try_read_buffered_reply();
    // Reads one complete reply directly into `sink` without allocating a
    // redis_value tree. Returns true when a full reply was consumed; captures
    // per-reply sink/command errors into `sink_failure` while leaving the wire synced.
    [[nodiscard]] bool try_read_buffered_reply_direct(redis_direct_sink* sink, std::exception_ptr& sink_failure);
    // Reads one complete reply into owned nodes. Throws
    // redis_error(io_error) when the connection is or becomes closed. A
    // non-null `input_time` receives the time of every socket read that
    // delivered bytes, so a subscription's idle clock restarts on partial
    // replies too.
    task<redis_value> read_reply(const operation_deadline& timeout, std::chrono::steady_clock::time_point* input_time = nullptr);
    // After try_read_buffered_reply_direct returns false, only the builder
    // retains the decoder. Cancellation may detach it during the socket read.
    task<void> finish_direct_reply(const operation_deadline& timeout, std::exception_ptr& sink_failure);

    void close() noexcept;
    // Cancellation/shutdown: records the reason so a resolve completing after
    // this point starts no connect or handshake, then closes the connection.
    void abort(client_abort_reason reason) noexcept;
    // Throws the redis_error of a recorded owner abort (cancelled or closing).
    void throw_if_aborted() const;

private:
    [[nodiscard]] client_idle_transport_status idle_status() noexcept;
    [[nodiscard]] std::array<char, redis_read_buffer_bytes>& ensure_read_buffer();
    void ensure_reader();
    void reset_reader() noexcept;
    [[nodiscard]] bool step_buffered_reply(redis_direct_sink* sink, std::optional<redis_value>* value_out, std::exception_ptr* sink_failure);
    task<void> finish_reply(const operation_deadline& timeout, std::chrono::steady_clock::time_point* input_time, std::optional<redis_value>* value_out, std::exception_ptr* sink_failure);
    // AUTH and SELECT require OK; HELLO requires a map or array matching the requested version.
    task<void> exchange_control_command(std::span<const std::string_view> args, operation_deadline deadline, redis_request_content content, std::optional<redis_protocol_version> hello = std::nullopt);

    const redis_config_storage& config_;
    client_tcp_transport transport_;
    std::string write_buffer_;
    std::unique_ptr<std::array<char, redis_read_buffer_bytes>> read_buffer_;
    // The reader borrows the builder and callback table, including at destruction.
    std::optional<redis_reply_builder> reply_builder_;
    std::unique_ptr<redisReader, redis_reader_deleter> reader_;
    std::size_t reply_bytes_{0};
    bool reply_in_progress_{false};
    bool parsing_reply_{false};
    bool connected_{false};
};

}  // namespace ruvia::detail
