#pragma once

#include <coroutine>
#include <cstdint>
#include <exception>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>

#include <asio/ip/tcp.hpp>
#else
#include <asio/posix/stream_descriptor.hpp>
#endif

#include <asio/error.hpp>
#include <asio/io_context.hpp>

#include "ruvia/db_executor.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/failure_report.h"

namespace ruvia::detail {

// Readiness classes a database driver can wait for. A wait completes on the
// first class that becomes ready.
enum class db_socket_readiness : std::uint8_t {
    none = 0,
    read = 1,
    write = 2,
    error = 4,
};

[[nodiscard]] constexpr db_socket_readiness operator|(db_socket_readiness left, db_socket_readiness right) noexcept {
    return static_cast<db_socket_readiness>(static_cast<std::uint8_t>(left) | static_cast<std::uint8_t>(right));
}

[[nodiscard]] constexpr bool has_db_socket_readiness(db_socket_readiness set, db_socket_readiness value) noexcept {
    return (static_cast<std::uint8_t>(set) & static_cast<std::uint8_t>(value)) != 0;
}

[[nodiscard]] constexpr bool is_single_db_socket_readiness(db_socket_readiness set) noexcept {
    const auto mask = static_cast<std::uint8_t>(set);
    return mask != 0U && (mask & (mask - 1U)) == 0U;
}

struct db_socket_wait_result final {
    // The class that completed first; none when the wait failed or was cancelled.
    db_socket_readiness ready_{db_socket_readiness::none};
    std::error_code error_{};
    // The slot deadline guarding this wait expired.
    bool expired_{false};
};

// Ruvia-owned duplicate of a database driver's connection socket, registered
// with ASIO for readiness waits.
//
// MariaDB and libpq own their native socket and close it themselves inside
// their read/write calls when the transport fails (libmariadb end_server,
// libpq pqDropConnection). Registering that handle directly would leave ASIO
// holding a handle the driver may close -- and the OS may reuse -- between two
// waits. A duplicate refers to the same socket object, so it observes the same
// readiness, but its handle belongs to Ruvia: the driver closing its own
// handle can neither invalidate nor be invalidated by it. The duplicate is
// therefore made and registered once per driver socket and kept until the
// pool closes the connection.
//
// The duplicate keeps the underlying connection open after the driver has
// closed its handle. The driver only does that on a transport failure, which
// the pool answers by closing the slot, and closing the slot closes the
// duplicate first so the driver's own close still ends the connection.
struct db_slot_socket final {
    explicit db_slot_socket(asio::io_context& io_context);

    db_slot_socket(const db_slot_socket&) = delete;
    db_slot_socket& operator=(const db_slot_socket&) = delete;

#if defined(_WIN32)
    using native_socket_type = std::uintptr_t;
    using waitable_type = asio::ip::tcp::socket;
    asio::ip::tcp::socket socket_;
    static constexpr native_socket_type invalid_socket = (std::numeric_limits<native_socket_type>::max)();
#else
    using native_socket_type = asio::posix::stream_descriptor::native_handle_type;
    using waitable_type = asio::posix::stream_descriptor;
    asio::posix::stream_descriptor descriptor_;
    static constexpr native_socket_type invalid_socket = -1;
#endif
    // The driver handle the open duplicate was made from.
    native_socket_type source_{invalid_socket};

    // Any-of readiness wait. The first completion cancels the others, and the
    // awaiting coroutine resumes only after every started handler has run, so
    // no outstanding operation still borrows the awaiter.
    class readiness_awaiter final {
    public:
        readiness_awaiter(db_slot_socket& socket, db_socket_readiness wanted) noexcept :
            socket_(socket),
            wanted_(wanted) {}

        [[nodiscard]] bool await_ready() const noexcept {
            return false;
        }
        void operator&() const = delete;
        [[nodiscard]] bool await_suspend(std::coroutine_handle<> continuation) noexcept;
        // Rethrows a failure to start a wait.
        [[nodiscard]] db_socket_wait_result await_resume() const;

    private:
        void start_single(waitable_type::wait_type wait_type) noexcept;
        void complete_single(std::error_code error) noexcept;
        void start(waitable_type::wait_type wait_type, db_socket_readiness readiness);
        void complete(db_socket_readiness readiness, std::error_code error) noexcept;

        db_slot_socket& socket_;
        db_socket_readiness wanted_;
        std::coroutine_handle<> continuation_{};
        db_socket_wait_result result_{};
        std::exception_ptr initiation_failure_{};
        std::uint8_t pending_{0};
        bool completed_{false};
    };

    // Duplicates and registers the driver's socket unless the open duplicate
    // already refers to this socket. When `verify_identity` is true (during
    // connection startup, when the driver may replace its socket on multi-host
    // failover with one that reuses the same handle value), the underlying
    // kernel socket object is also verified before reusing the duplicate.
    [[nodiscard]] std::error_code attach(native_socket_type driver_socket, bool verify_identity = false) noexcept;
    [[nodiscard]] readiness_awaiter wait(db_socket_readiness wanted) & noexcept {
        return readiness_awaiter(*this, wanted);
    }
    readiness_awaiter wait(db_socket_readiness) && = delete;
    void cancel() noexcept;
    // Cancels pending waits and closes the duplicate, leaving the driver's
    // socket open and unregistered.
    void close() noexcept;

private:
    [[nodiscard]] bool same_underlying_socket(native_socket_type driver_socket) noexcept;
    [[nodiscard]] waitable_type& waitable() noexcept;
};

// Puts a driver-owned socket into non-blocking mode. A driver whose
// asynchronous API suspends on EAGAIN cannot suspend at all while its socket
// blocks, so it runs the whole operation inside the call that was supposed to
// start it.
[[nodiscard]] std::error_code set_db_socket_non_blocking(db_slot_socket::native_socket_type driver_socket) noexcept;

// What a look at an idle pooled connection's socket finds.
enum class db_idle_socket_status : std::uint8_t {
    quiet,
    // Bytes wait to be read.
    pending_data,
    // End of stream or a socket error: the server ended the session.
    closed,
};

// Peeks at most one byte of a driver-owned socket without blocking and
// without taking it from the driver (Pingora's test_reusable_stream). Both
// drivers keep their socket non-blocking: libpq always, MariaDB through
// set_db_socket_non_blocking().
[[nodiscard]] db_idle_socket_status peek_db_idle_socket(db_slot_socket::native_socket_type driver_socket) noexcept;

enum class db_deadline_kind : std::uint8_t {
    resolve,
    socket,
    // A driver-requested timed pause without a socket wait (MariaDB connect).
    sleep,
};

// A socket error ends the connection. A cancelled wait does not: it expired,
// or it was woken to be armed again.
inline void check_db_socket_wait(const db_socket_wait_result& result, db_driver driver, std::string_view name) {
    if (result.error_ && result.error_ != asio::error::operation_aborted) {
        throw db_error(backend_error_code::io_error, driver, std::string(name).append(" socket wait failed: ").append(error_code_text(result.error_)),
            db_error_info{.kind_ = db_error_kind::connection_lost, .vendor_code_ = result.error_.value()});
    }
}

}  // namespace ruvia::detail
