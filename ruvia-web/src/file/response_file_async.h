#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <system_error>
#include <utility>

#include <asio/buffer.hpp>
#include <asio/error.hpp>
#include <asio/execution_context.hpp>
#include <asio/io_context.hpp>

#include "file/response_file.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/operation_abort.h"
#include "ruvia/worker_signal.h"

#if defined(__linux__) && defined(SYS_io_uring_setup) && defined(SYS_io_uring_enter) && defined(SYS_io_uring_register) && __has_include(<linux/io_uring.h>)
#include <linux/io_uring.h>
#if defined(IORING_FEAT_SINGLE_MMAP) && defined(ASIO_HAS_POSIX_STREAM_DESCRIPTOR)
#include <sys/eventfd.h>
#include <sys/mman.h>

#include <asio/posix/stream_descriptor.hpp>
#define RUVIA_WEB_FILE_URING
#endif
#elif defined(_WIN32) && defined(ASIO_HAS_WINDOWS_RANDOM_ACCESS_HANDLE)
#include <asio/windows/random_access_handle.hpp>
#define RUVIA_WEB_FILE_IOCP
#endif

#if defined(RUVIA_WEB_FILE_URING) || defined(RUVIA_WEB_FILE_IOCP)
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

#if defined(RUVIA_WEB_FILE_IOCP)
    explicit native_reader(const worker_ref& worker) :
        file_(asio_executor(worker)) {}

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
#else
    class ring;
    explicit native_reader(ring& queue) noexcept :
        ring_(queue) {}

    [[nodiscard]] static bool submit(const std::shared_ptr<native_reader>& reader, std::uint64_t offset, char* output, std::size_t bytes);
    void cancel() noexcept;

    [[nodiscard]] bool unsupported() const noexcept {
        return error_ == std::errc::operation_not_supported || error_ == std::errc::function_not_supported || error_ == std::errc::invalid_argument || error_ == std::errc::operation_not_permitted;
    }

    ring& ring_;
    std::uint64_t tag_{};
#endif
};

#if defined(RUVIA_WEB_FILE_URING)
// A worker owns a single-submitter ring through its actual Asio context. The
// kernel sees only positioned, forced-async reads and best-effort cancels.
// The eventfd is watched only while work is in flight, never keeping an idle
// worker alive. No liburing or Asio-wide backend switch is required.
class response_file_source::native_reader::ring final : public asio::execution_context::service {
    static constexpr unsigned depth = 64;
    // The musl toolchain ships the original 5.4 UAPI. These stable SQE values
    // were added in 5.5/5.6; older kernels reject the SQE and use the pool.
#if defined(IORING_FEAT_FAST_POLL)
    static constexpr std::uint8_t read_op = IORING_OP_READ;
    static constexpr std::uint8_t cancel_op = IORING_OP_ASYNC_CANCEL;
    static constexpr std::uint8_t force_async = IOSQE_ASYNC;
#else
    static constexpr std::uint8_t read_op = 22;
    static constexpr std::uint8_t cancel_op = 14;
    static constexpr std::uint8_t force_async = 1U << 4;
#endif

    struct unmap final {
        std::size_t length_{};
        void operator()(void* memory) const noexcept {
            ::munmap(memory, length_);
        }
    };
    using mapping = std::unique_ptr<void, unmap>;

    [[nodiscard]] static mapping map(int fd, std::size_t bytes, off_t offset) noexcept {
        auto* memory = ::mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fd, offset);
        return mapping(memory == MAP_FAILED ? nullptr : memory, unmap{bytes});
    }

    template <typename value_type>
    [[nodiscard]] value_type* at(std::uint32_t offset) const noexcept {
        auto* bytes = static_cast<std::byte*>(queues_.get());
        return static_cast<value_type*>(static_cast<void*>(bytes + offset));
    }

public:
    inline static const asio::execution_context::id id{};

    explicit ring(asio::io_context& context) :
        service(context),
        events_(context) {
        io_uring_params parameters{};
        native_file_descriptor descriptor(static_cast<int>(::syscall(SYS_io_uring_setup, depth, &parameters)));
        if (!descriptor || (parameters.features & IORING_FEAT_SINGLE_MMAP) == 0) {
            return;
        }
        native_file_descriptor event(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
        const int notify_fd = event.get();
        if (!event || ::syscall(SYS_io_uring_register, descriptor.get(), IORING_REGISTER_EVENTFD, &notify_fd, 1U) != 0) {
            return;
        }
        const auto sq_bytes = parameters.sq_off.array + parameters.sq_entries * sizeof(std::uint32_t);
        const auto cq_bytes = parameters.cq_off.cqes + parameters.cq_entries * sizeof(io_uring_cqe);
        auto queues = map(descriptor.get(), (std::max)(sq_bytes, cq_bytes), IORING_OFF_SQ_RING);
        auto entries = map(descriptor.get(), parameters.sq_entries * sizeof(io_uring_sqe), IORING_OFF_SQES);
        if (!queues || !entries) {
            return;
        }
        std::error_code error;
        events_.assign(event.get(), error);
        if (error) {
            return;
        }
        static_cast<void>(event.release());
        descriptor_ = std::move(descriptor);
        queues_ = std::move(queues);
        entries_ = std::move(entries);
        sq_head_ = at<std::uint32_t>(parameters.sq_off.head);
        sq_tail_ = at<std::uint32_t>(parameters.sq_off.tail);
        sq_mask_ = parameters.sq_entries - 1;
        auto* indices = at<std::uint32_t>(parameters.sq_off.array);
        for (std::uint32_t index = 0; index < parameters.sq_entries; ++index) {
            indices[index] = index;
        }
        cq_head_ = at<std::uint32_t>(parameters.cq_off.head);
        cq_tail_ = at<std::uint32_t>(parameters.cq_off.tail);
        cq_mask_ = parameters.cq_entries - 1;
        completions_ = at<io_uring_cqe>(parameters.cq_off.cqes);
    }

    [[nodiscard]] bool available() const noexcept {
        return descriptor_ && !disabled_;
    }

    [[nodiscard]] bool read(const std::shared_ptr<native_reader>& reader, std::uint64_t offset, char* output, std::size_t bytes) {
        // Bound outstanding CQEs (including cancels), not just queued SQEs.
        if (disabled_ || outstanding_ >= depth || !std::in_range<off_t>(offset)) {
            return false;
        }
        do {
            ++next_tag_;
        } while (next_tag_ == 0 || pending_[next_tag_ % depth]);
        io_uring_sqe entry{};
        entry.opcode = read_op;
        entry.flags = force_async;
        entry.fd = reader->input_.get();
        entry.off = offset;
        entry.addr = reinterpret_cast<std::uintptr_t>(output);
        entry.len = static_cast<std::uint32_t>(bytes);
        entry.user_data = next_tag_;
        if (!armed_) {
            arm();
        }
        if (!post(entry)) {
            if (outstanding_ == 0) {
                std::error_code ignored;
                events_.cancel(ignored);
            }
            return false;
        }
        reader->tag_ = next_tag_;
        pending_[next_tag_ % depth] = reader;
        return true;
    }

    void cancel(std::uint64_t tag) noexcept {
        // A cancel has its own CQE (tag zero). Never reuse the cancelled
        // operation's storage until the original read CQE has been consumed.
        if (outstanding_ <= cq_mask_) {
            io_uring_sqe entry{};
            entry.opcode = cancel_op;
            entry.fd = -1;
            entry.addr = tag;
            static_cast<void>(post(entry));
        }
    }

private:
    void shutdown() override {
        // Worker contexts drain native operations before releasing storage.
        if (outstanding_ != 0) {
            std::terminate();
        }
        std::error_code ignored;
        events_.close(ignored);
    }

    [[nodiscard]] bool post(const io_uring_sqe& entry) noexcept {
        // No SQPOLL: only this worker's enter() consumes the one published
        // entry. If the syscall is refused, roll back only an unconsumed SQE.
        const std::atomic_ref tail(*sq_tail_);
        const auto index = tail.load(std::memory_order_relaxed);
        static_cast<io_uring_sqe*>(entries_.get())[index & sq_mask_] = entry;
        tail.store(index + 1, std::memory_order_release);
        const auto submitted = ::syscall(SYS_io_uring_enter, descriptor_.get(), 1U, 0U, 0U, nullptr, 0U);
        if (submitted != 1 && std::atomic_ref(*sq_head_).load(std::memory_order_acquire) == index) {
            // A sandbox can allow setup and registration but refuse enter.
            if (submitted < 0 && (errno == ENOSYS || errno == EPERM || errno == EACCES)) {
                disabled_ = true;
            }
            tail.store(index, std::memory_order_release);
            return false;
        }
        ++outstanding_;
        return true;
    }

    void arm() {
        events_.async_read_some(asio::buffer(&notifications_, sizeof(notifications_)), [this](std::error_code error, std::size_t) noexcept {
            armed_ = false;
            if (error && error != asio::error::operation_aborted) {
                // Losing the only completion channel after handoff would free
                // buffers while the kernel may still be writing them.
                std::terminate();
            }
            const std::atomic_ref head(*cq_head_);
            auto index = head.load(std::memory_order_relaxed);
            const auto tail = std::atomic_ref(*cq_tail_).load(std::memory_order_acquire);
            while (index != tail) {
                const auto& entry = completions_[index++ & cq_mask_];
                --outstanding_;
                if (entry.user_data != 0) {
                    auto reader = std::move(pending_[entry.user_data % depth]);
                    if (entry.res < 0) {
                        reader->complete(std::error_code(-entry.res, std::system_category()), 0);
                    } else {
                        reader->complete({}, static_cast<std::size_t>(entry.res));
                    }
                }
            }
            head.store(index, std::memory_order_release);
            if (outstanding_ != 0) {
                arm();
            }
        });
        armed_ = true;
    }

    native_file_descriptor descriptor_;
    asio::posix::stream_descriptor events_;
    mapping queues_{nullptr, unmap{}};
    mapping entries_{nullptr, unmap{}};
    std::uint32_t* sq_head_{};
    std::uint32_t* sq_tail_{};
    std::uint32_t sq_mask_{};
    std::uint32_t* cq_head_{};
    std::uint32_t* cq_tail_{};
    std::uint32_t cq_mask_{};
    io_uring_cqe* completions_{};
    std::array<std::shared_ptr<native_reader>, depth> pending_{};
    std::uint64_t next_tag_{};
    std::uint64_t notifications_{};
    unsigned outstanding_{};
    bool armed_{};
    bool disabled_{};
};

inline bool response_file_source::native_reader::submit(const std::shared_ptr<native_reader>& reader, std::uint64_t offset, char* output, std::size_t bytes) {
    return reader->ring_.read(reader, offset, output, bytes);
}

inline void response_file_source::native_reader::cancel() noexcept {
    ring_.cancel(tag_);
}
#endif

}  // namespace ruvia::detail
#endif
