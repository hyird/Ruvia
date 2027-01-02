#include "sql/execution/db_slot_socket.h"

#include <coroutine>
#include <exception>
#include <system_error>

#if defined(_WIN32)
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace ruvia::detail {

#if defined(_WIN32)
db_slot_socket::db_slot_socket(asio::io_context& io_context) :
    socket_(io_context) {}
#else
db_slot_socket::db_slot_socket(asio::io_context& io_context) :
    descriptor_(io_context) {}
#endif

db_slot_socket::waitable_type& db_slot_socket::waitable() noexcept {
#if defined(_WIN32)
    return socket_;
#else
    return descriptor_;
#endif
}

bool db_slot_socket::readiness_awaiter::await_suspend(std::coroutine_handle<> continuation) noexcept {
    continuation_ = continuation;
    if (is_single_db_socket_readiness(wanted_)) {
        switch (wanted_) {
            case db_socket_readiness::read:
                start_single(waitable_type::wait_read);
                return pending_ != 0;
            case db_socket_readiness::write:
                start_single(waitable_type::wait_write);
                return pending_ != 0;
            case db_socket_readiness::error:
                start_single(waitable_type::wait_error);
                return pending_ != 0;
            case db_socket_readiness::none:
                return false;
        }
    }
    try {
        // Count an operation only after Asio accepts it. If a later initiation
        // throws, cancel and stay suspended until the already-published
        // handlers have drained before surfacing the original exception.
        if (has_db_socket_readiness(wanted_, db_socket_readiness::read)) {
            start(waitable_type::wait_read, db_socket_readiness::read);
        }
        if (has_db_socket_readiness(wanted_, db_socket_readiness::write)) {
            start(waitable_type::wait_write, db_socket_readiness::write);
        }
        if (has_db_socket_readiness(wanted_, db_socket_readiness::error)) {
            start(waitable_type::wait_error, db_socket_readiness::error);
        }
    } catch (...) {
        initiation_failure_ = std::current_exception();
        completed_ = true;
        if (pending_ != 0) {
            socket_.cancel();
        }
    }
    return pending_ != 0;
}

void db_slot_socket::readiness_awaiter::start_single(waitable_type::wait_type wait_type) noexcept {
    try {
        socket_.waitable().async_wait(wait_type, [this](std::error_code wait_error) noexcept {
            complete_single(wait_error);
        });
        pending_ = 1;
    } catch (...) {
        initiation_failure_ = std::current_exception();
    }
}

void db_slot_socket::readiness_awaiter::complete_single(std::error_code error) noexcept {
    result_.error_ = error;
    if (!error) {
        result_.ready_ = wanted_;
    }
    pending_ = 0;
    continuation_.resume();
}

void db_slot_socket::readiness_awaiter::start(waitable_type::wait_type wait_type, db_socket_readiness readiness) {
    socket_.waitable().async_wait(wait_type, [this, readiness](std::error_code wait_error) noexcept {
        complete(readiness, wait_error);
    });
    ++pending_;
}

void db_slot_socket::readiness_awaiter::complete(db_socket_readiness readiness, std::error_code error) noexcept {
    if (!completed_) {
        completed_ = true;
        result_.error_ = error;
        if (!error) {
            result_.ready_ = readiness;
        }
        if (pending_ > 1) {
            socket_.cancel();
        }
    }
    if (--pending_ == 0) {
        // Asio releases each wait operation before invoking its handler, so
        // once the last handler runs nothing still borrows this awaiter.
        continuation_.resume();
    }
}

db_socket_wait_result db_slot_socket::readiness_awaiter::await_resume() const {
    if (initiation_failure_ != nullptr) {
        std::rethrow_exception(initiation_failure_);
    }
    return result_;
}

bool db_slot_socket::same_underlying_socket(native_socket_type driver_socket) noexcept {
#if defined(_WIN32)
    if (!socket_.is_open()) {
        return false;
    }
    using compare_object_handles_fn = BOOL(WINAPI*)(HANDLE, HANDLE);
    static const compare_object_handles_fn compare_handles = []() noexcept -> compare_object_handles_fn {
        const HMODULE kernelbase = ::GetModuleHandleW(L"kernelbase.dll");
        if (kernelbase == nullptr) {
            return nullptr;
        }
        return reinterpret_cast<compare_object_handles_fn>(::GetProcAddress(kernelbase, "CompareObjectHandles"));
    }();
    if (compare_handles == nullptr) {
        return false;
    }
    return compare_handles(
               reinterpret_cast<HANDLE>(static_cast<SOCKET>(driver_socket)),
               reinterpret_cast<HANDLE>(static_cast<SOCKET>(socket_.native_handle()))) != FALSE;
#else
    if (!descriptor_.is_open()) {
        return false;
    }
    struct stat driver_stat{};
    struct stat duplicate_stat{};
    if (::fstat(driver_socket, &driver_stat) != 0 || ::fstat(descriptor_.native_handle(), &duplicate_stat) != 0) {
        return false;
    }
    return driver_stat.st_ino != 0 && driver_stat.st_dev == duplicate_stat.st_dev && driver_stat.st_ino == duplicate_stat.st_ino;
#endif
}

std::error_code db_slot_socket::attach(native_socket_type driver_socket, bool verify_identity) {
    if (driver_socket == invalid_socket) {
        return std::make_error_code(std::errc::bad_file_descriptor);
    }
    if (source_ == driver_socket && (!verify_identity || same_underlying_socket(driver_socket))) {
        return {};
    }
    close();
    std::error_code ec;
#if defined(_WIN32)
    // WSADuplicateSocket is the documented way to duplicate a socket
    // (DuplicateHandle bypasses layered providers). Within one process the
    // result is a second handle to the same kernel socket object, so the IOCP
    // association made below covers the driver's handle too. The drivers only
    // issue synchronous, non-overlapped calls on it, which post no completion
    // packets.
    int socket_type = 0;
    int socket_type_len = sizeof(socket_type);
    if (::getsockopt(static_cast<SOCKET>(driver_socket), SOL_SOCKET, SO_TYPE, reinterpret_cast<char*>(&socket_type), &socket_type_len) != 0) {
        return std::error_code(::WSAGetLastError(), std::system_category());
    }
    if (socket_type != SOCK_STREAM) {
        return std::make_error_code(std::errc::address_family_not_supported);
    }
    WSAPROTOCOL_INFOW protocol_info{};
    if (::WSADuplicateSocketW(static_cast<SOCKET>(driver_socket), ::GetCurrentProcessId(), &protocol_info) != 0) {
        return std::error_code(::WSAGetLastError(), std::system_category());
    }
    if (protocol_info.iSocketType != SOCK_STREAM || (protocol_info.iAddressFamily != AF_INET && protocol_info.iAddressFamily != AF_INET6)) {
        return std::make_error_code(std::errc::address_family_not_supported);
    }
    const SOCKET duplicate = ::WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &protocol_info, 0, WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (duplicate == INVALID_SOCKET) {
        return std::error_code(::WSAGetLastError(), std::system_category());
    }
#else
    const int duplicate = ::fcntl(driver_socket, F_DUPFD_CLOEXEC, 0);
    if (duplicate < 0) {
        return std::error_code(errno, std::system_category());
    }
#endif
    // Even the error_code overload can throw while allocating reactor state.
    // Asio owns the duplicate only after assign succeeds.
    struct pending_duplicate final {
        native_socket_type handle_;
        ~pending_duplicate() {
            if (handle_ != invalid_socket) {
#if defined(_WIN32)
                (void)::closesocket(handle_);
#else
                (void)::close(handle_);
#endif
            }
        }
    } pending{duplicate};
#if defined(_WIN32)
    socket_.assign(protocol_info.iAddressFamily == AF_INET ? asio::ip::tcp::v4() : asio::ip::tcp::v6(), duplicate, ec);
#else
    descriptor_.assign(duplicate, ec);
#endif
    if (ec) {
        return ec;
    }
    pending.handle_ = invalid_socket;
    source_ = driver_socket;
    return {};
}

void db_slot_socket::cancel() noexcept {
    std::error_code ignored;
    waitable().cancel(ignored);
}

void db_slot_socket::close() noexcept {
    std::error_code ec;
#if defined(_WIN32)
    // The duplicate is a second handle to the driver's socket object, and an
    // IOCP association belongs to that object rather than to a handle.
    // Closing only the duplicate would leave the driver's socket associated
    // with this io_context, and a later duplicate of the same socket could
    // not register. Dissociate first; if that fails, the plain close below
    // still runs and such a later registration reports the failure.
    if (socket_.is_open()) {
        const auto released = socket_.release(ec);
        if (!ec) {
            (void)::closesocket(released);
        }
    }
#endif
    // Asio invalidates its handle even when the close reports an error, and
    // the handle is ours alone, so there is nothing to retry.
    waitable().close(ec);
    source_ = invalid_socket;
}

std::error_code set_db_socket_non_blocking(db_slot_socket::native_socket_type driver_socket) noexcept {
#if defined(_WIN32)
    u_long non_blocking = 1;
    if (::ioctlsocket(static_cast<SOCKET>(driver_socket), FIONBIO, &non_blocking) != 0) {
        return std::error_code(::WSAGetLastError(), std::system_category());
    }
#else
    const int flags = ::fcntl(driver_socket, F_GETFL, 0);
    if (flags < 0 || ((flags & O_NONBLOCK) == 0 && ::fcntl(driver_socket, F_SETFL, flags | O_NONBLOCK) != 0)) {
        return std::error_code(errno, std::system_category());
    }
#endif
    return {};
}

db_idle_socket_status peek_db_idle_socket(db_slot_socket::native_socket_type driver_socket) noexcept {
    char byte{};
#if defined(_WIN32)
    const int received = ::recv(static_cast<SOCKET>(driver_socket), &byte, 1, MSG_PEEK);
    if (received == SOCKET_ERROR) {
        return ::WSAGetLastError() == WSAEWOULDBLOCK ? db_idle_socket_status::quiet : db_idle_socket_status::closed;
    }
#else
    ssize_t received = 0;
    do {
        received = ::recv(driver_socket, &byte, 1, MSG_PEEK | MSG_DONTWAIT);
    } while (received < 0 && errno == EINTR);
    if (received < 0) {
        return errno == EAGAIN || errno == EWOULDBLOCK ? db_idle_socket_status::quiet : db_idle_socket_status::closed;
    }
#endif
    return received == 0 ? db_idle_socket_status::closed : db_idle_socket_status::pending_data;
}

}  // namespace ruvia::detail
