#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <system_error>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/error.hpp>

#include "file/response_file.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/operation_abort.h"
#include "ruvia/worker_signal.h"

#if defined(_WIN32) && defined(ASIO_HAS_WINDOWS_RANDOM_ACCESS_HANDLE)
#include <asio/windows/random_access_handle.hpp>
#define RUVIA_WEB_FILE_IOCP
#endif

#if defined(RUVIA_WEB_FILE_IOCP)
namespace ruvia::detail {

// One request at a time per source. The native completion owns this object,
// including the destination of the DMA/copy, even if the deadline or stop
// wins. Only the worker can detach/notify the coroutine's borrowed signal.
struct response_file_source::native_reader final {
    operation_abort_source abort_;
    native_file_descriptor input_;
    read_buffer buffer_;
    worker_signal* waiting_{};
    std::error_code error_;
    std::size_t count_{};

    explicit native_reader(const worker_ref& worker) :
        file_(asio_executor(worker)) {}

    void complete(std::error_code error, std::size_t count) noexcept {
        if (auto* waiting = std::exchange(waiting_, nullptr)) {
            error_ = error;
            count_ = count;
            waiting->notify();
        }
    }

    void interrupt() noexcept {
        if (auto* waiting = std::exchange(waiting_, nullptr)) {
            cancel();
            waiting->notify();
        }
    }

    [[nodiscard]] bool assign(native_file_descriptor input) {
        std::error_code error;
        file_.assign(input.get(), error);
        if (error) {
            return false;
        }
        static_cast<void>(input.release());
        return true;
    }

    [[nodiscard]] static bool submit(const std::shared_ptr<native_reader>& reader, std::uint64_t offset, char* output, std::size_t bytes) {
        reader->file_.async_read_some_at(offset, asio::buffer(output, bytes), [reader](std::error_code error, std::size_t count) noexcept {
            if (error == asio::error::eof || error.value() == ERROR_HANDLE_EOF) {
                error = std::make_error_code(std::errc::state_not_recoverable);
            }
            reader->complete(error, count);
        });
        return true;
    }

    [[nodiscard]] bool unsupported() const noexcept {
        return error_.value() == ERROR_NOT_SUPPORTED || error_.value() == ERROR_INVALID_FUNCTION || error_.value() == ERROR_INVALID_PARAMETER || error_.value() == ERROR_CALL_NOT_IMPLEMENTED;
    }

    void cancel() noexcept {
        std::error_code ignored;
        file_.cancel(ignored);
    }

    asio::windows::random_access_handle file_;
};

}  // namespace ruvia::detail
#endif
