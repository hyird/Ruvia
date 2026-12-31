#include "file/response_file.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <new>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <utility>

#if !defined(_WIN32)
#include <fcntl.h>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif
#endif

#include "file/response_file_async.h"
#include "ruvia/asio_bridge.h"
#include "ruvia/blocking_pool.h"
#include "ruvia/function_ref.h"
#include "ruvia/http_error.h"
#include "ruvia/http_protocol.h"
#include "ruvia/http_response.h"
#include "ruvia/operation_abort.h"
#include "ruvia/operation_options.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_signal.h"

namespace ruvia::detail {

namespace {

#if !defined(_WIN32)
// Opens `relative` ('/'-separated, as an index records it) below `directory`
// one component at a time, refusing a symlink, "." or ".." in any component.
[[nodiscard]] native_file_descriptor open_native_file_beneath_by_components(int directory, std::string_view relative, std::error_code& ec) noexcept {
    // NAME_MAX of every supported filesystem; a longer component cannot exist.
    constexpr std::size_t max_component_bytes = 255;
    std::array<char, max_component_bytes + 1> component{};
    native_file_descriptor parent;
    for (;;) {
        const auto separator = relative.find('/');
        const auto name = relative.substr(0, separator);
        if (name.empty() || name == "." || name == "..") {
            ec = std::make_error_code(std::errc::permission_denied);
            return native_file_descriptor();
        }
        if (name.size() > max_component_bytes) {
            ec = std::make_error_code(std::errc::filename_too_long);
            return native_file_descriptor();
        }
        std::memcpy(component.data(), name.data(), name.size());
        component[name.size()] = '\0';
        const int at = parent ? parent.get() : directory;
        if (separator == std::string_view::npos) {
            native_file_descriptor input(::openat(at, component.data(), native_file_open_flags | O_NOFOLLOW));
            ec = input ? std::error_code{} : last_native_file_error();
            return input;
        }
        // O_DIRECTORY | O_NOFOLLOW fails on a symlink rather than opening it.
        native_file_descriptor next(::openat(at, component.data(), native_directory_open_flags | O_NOFOLLOW));
        if (!next) {
            ec = last_native_file_error();
            return native_file_descriptor();
        }
        parent = std::move(next);
        relative.remove_prefix(separator + 1);
    }
}
#endif

// A file removed, replaced or rewritten since its response was framed: a
// deployment race the client sees as an error response, not a server fault.
[[nodiscard]] bool is_file_changed_since_framing(std::error_code error) noexcept {
    return error == std::errc::no_such_file_or_directory || error == std::errc::not_a_directory || error == std::errc::state_not_recoverable;
}

}  // namespace

#if !defined(_WIN32)
native_file_descriptor open_native_file_beneath(int directory, const http_native_path_char* relative, std::error_code& ec) noexcept {
#if defined(__linux__) && defined(SYS_openat2)
    // The kernel ABI (include/uapi/linux/openat2.h) defined here so the build
    // only needs the syscall number from the libc headers.
    struct native_open_how final {
        std::uint64_t flags_;
        std::uint64_t mode_;
        std::uint64_t resolve_;
    };
    constexpr std::uint64_t native_resolve_no_magiclinks = 0x02;
    constexpr std::uint64_t native_resolve_no_symlinks = 0x04;
    constexpr std::uint64_t native_resolve_beneath = 0x08;
    constexpr native_open_how how{.flags_ = static_cast<std::uint64_t>(native_file_open_flags | O_NOFOLLOW), .mode_ = 0, .resolve_ = native_resolve_beneath | native_resolve_no_symlinks | native_resolve_no_magiclinks};
    const auto opened = ::syscall(SYS_openat2, directory, relative, &how, sizeof(how));
    if (opened >= 0) {
        ec = {};
        return native_file_descriptor(static_cast<int>(opened));
    }
    // Syscall availability can differ between pool threads. Fall back only
    // for this open, never for a path resolution error.
    const int error = errno;
    if (error != ENOSYS && error != EPERM) {
        ec = std::error_code(error, std::system_category());
        return native_file_descriptor();
    }
#endif
    return open_native_file_beneath_by_components(directory, relative, ec);
}
#endif

response_file_failure response_file_failure::read_failed(std::error_code error) {
    if (is_file_changed_since_framing(error)) {
        return response_file_failure(false, nullptr);
    }
    return response_file_failure(false, std::make_exception_ptr(std::system_error(error, "file response body read failed")));
}

response_file_failure response_file_failure::read_not_completed(blocking_status status) {
    // A worker without a pool is a configuration fault, and an open or read
    // still unfinished after the write timeout is a stalled filesystem.
    // Overload and shutdown are not faults of this response.
    std::exception_ptr fault;
    if (status == blocking_status::unavailable) {
        fault = std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::operation_not_supported), "file response needs a blocking pool"));
    } else if (status == blocking_status::timed_out) {
        fault = std::make_exception_ptr(std::system_error(std::make_error_code(std::errc::timed_out), "file response I/O timed out"));
    }
    return response_file_failure(true, std::move(fault));
}

response_file_failure response_file_failure::read_threw(std::exception_ptr exception) noexcept {
    return response_file_failure(false, std::move(exception));
}

http_error_view response_file_failure::response_error() const noexcept {
    if (unavailable_) {
        return http_error_view{.status_ = ruvia::http_status::service_unavailable, .code_ = "file_read_unavailable", .message_ = "file could not be read in time"};
    }
    return http_error_view{.status_ = ruvia::http_status::internal_server_error, .code_ = "file_read_failed", .message_ = "file could not be read"};
}

void response_file_failure::throw_error() const {
    if (fault_) {
        std::rethrow_exception(fault_);
    }
    const auto error = response_error();
    throw http_protocol_error(error.status(), unavailable_ ? static_text{"file_read_unavailable"} : static_text{"file_read_failed"}, error.message());
}

char* response_file_source::read_buffer::prepare(std::size_t bytes) & {
    if (buffer_ == nullptr || bytes > capacity_) {
        buffer_ = std::make_unique_for_overwrite<char[]>(bytes);
        capacity_ = bytes;
    }
    return buffer_.get();
}

void response_file_source::read_buffer::reset() noexcept {
    buffer_.reset();
    capacity_ = 0;
}

response_file_source::response_file_source(const http_response& response, response_file_io io) :
    response_(response),
    io_(std::move(io)),
    segment_count_(response.body_segment_count()) {}

void response_file_source::select_file(http_response_file_view file) {
    // Multipart byte ranges name the same file view: keep its validated
    // handle and only reposition.
    const auto* const opened = file.opened_file();
    if (current_path_ != file.native_path_c_str() || current_opened_ != opened || state_.identity_ != file.identity() || state_.size_ != file.size()) {
        if (opened == nullptr) {
            state_.path_.assign(file.native_path_c_str());
        } else {
            http_native_path_string().swap(state_.path_);
        }
        current_path_ = file.native_path_c_str();
        current_opened_ = opened;
        reader_.reset();
        native_disabled_ = false;
#if defined(__linux__)
        state_.cached_read_supported_ = true;
#elif defined(_WIN32)
        state_.overlapped_.reset();
#endif
        state_.size_ = file.size();
        state_.identity_ = file.identity();
        state_.validated_ = false;
        state_.input_.reset();
        if (opened != nullptr) {
            // An independent handle travels with the read state: a cancelled
            // response may be destroyed before a late read finishes. Only a
            // response without an opened handle needs an owned fallback path.
            state_.input_ = duplicate_native_file(*opened, state_.error_);
        }
    }
    state_.position_ = file.offset();
}

void response_file_source::read_ahead(read_state& state, std::size_t bytes, bool completes_range) {
    if (!state.validated_) {
        if (!state.input_) {
            state.input_ = open_native_file(state.path_.c_str(), state.error_);
            if (state.error_) {
                return;
            }
        }
        state.error_ = validate_native_file(state.input_.get(), state.identity_, state.size_);
        if (state.error_) {
            return;
        }
        state.validated_ = true;
#if defined(RUVIA_WEB_FILE_IOCP)
        if (bytes == 0 && state.size_ != 0) {
            // An independent OVERLAPPED handle can join this worker's IOCP
            // without changing the framing handle or repeating a path lookup.
            // Keep the original for validation and synchronous pool fallback.
            constexpr DWORD flags = FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OVERLAPPED | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS;
            state.overlapped_ = native_file_descriptor(::ReOpenFile(state.input_.get(), GENERIC_READ, native_file_share_mode, flags));
        }
#endif
    }
    const auto remaining = bytes - state.filled_;
    if (remaining != 0) {
        state.error_ = read_native_file_at(state.input_.get(), state.position_, state.buffer_.prepare(bytes) + state.filled_, remaining);
        if (state.error_) {
            return;
        }
    }
    state.filled_ = bytes;
    state.position_ += remaining;
    if (completes_range) {
        state.error_ = validate_native_file(state.input_.get(), state.identity_, state.size_);
    }
}

bool response_file_source::settle_read() {
    if (state_.error_ && !failure_) {
        failure_.emplace(response_file_failure::read_failed(state_.error_));
    }
    return !failure_;
}

std::variant<bool, task<bool>> response_file_source::fill(std::size_t bytes, bool completes_range, operation_deadline deadline) {
    if (!settle_read()) {
        return false;
    }
    if (io_.stop_.stop_requested() || !io_.worker_.accepting()) {
        failure_.emplace(response_file_failure::read_not_completed(blocking_status::cancelled));
        return false;
    }
    if (deadline.expired()) {
        failure_.emplace(response_file_failure::read_not_completed(blocking_status::timed_out));
        return false;
    }
    deadline = deadline.constrained_by(io_.timeout_);
    state_.filled_ = 0;
#if defined(__linux__)
    // A partial cache hit is the prefix of this very read. Snapshot checks
    // can block on metadata I/O even for a full hit, so never do them here.
    if (bytes != 0 && state_.validated_ && state_.cached_read_supported_) {
        state_.filled_ = read_native_file_cached(state_.input_.get(), state_.position_, state_.buffer_.prepare(bytes), bytes, state_.cached_read_supported_);
        state_.position_ += state_.filled_;
        if (state_.filled_ == bytes && !(completes_range && state_.identity_.requires_validation())) {
            return true;
        }
    }
#endif
#if defined(RUVIA_WEB_FILE_IOCP)
    if (state_.filled_ < bytes && !native_disabled_) {
        return fill_native(bytes, completes_range, deadline);
    }
#endif
    return fill_offloaded(bytes, completes_range, deadline);
}

#if defined(RUVIA_WEB_FILE_IOCP)
task<bool> response_file_source::fill_native(std::size_t bytes, bool completes_range, operation_deadline deadline) {
    // Open, every short read, possible pool fallback and final validation
    // consume the same absolute budget, not a fresh timeout per phase.
    if (!state_.validated_ && !(co_await fill_offloaded(0, false, deadline))) {
        co_return false;
    }
    if (!reader_) {
        if (state_.overlapped_) {
            reader_ = std::make_shared<native_reader>(io_.worker_);
            if (!reader_->assign(std::move(state_.overlapped_))) {
                reader_.reset();
            }
        }
        if (!reader_) {
            native_disabled_ = true;
            co_return co_await fill_offloaded(bytes, completes_range, deadline);
        }
    }

    worker_signal ready(io_.worker_);
    // An otherwise unbounded native wait still observes worker timer shutdown.
    const operation_options options{
        .timeout_ = operation_timeout(deadline.deadline().value_or((operation_deadline::clock_type::time_point::max)())),
        .stop_token_ = io_.stop_,
    };
    try {
        auto& reader = *reader_;
        const operation_abort_guard guard(io_.worker_, options, function_ref<void() noexcept>::from_member<&native_reader::interrupt>(reader), "file response read");
        reader.input_ = std::move(state_.input_);
        reader.buffer_ = std::move(state_.buffer_);
        auto* const output = reader.buffer_.prepare(bytes);
        while (!guard.interrupted() && state_.filled_ < bytes) {
            if (!native_reader::submit(reader_, state_.position_, output + state_.filled_, bytes - state_.filled_)) {
                break;
            }
            // Neither backend can invoke a completion inline. Both the native
            // completion and the guard detach the signal before notifying it.
            reader.waiting_ = &ready;
            co_await ready.wait();
            if (guard.interrupted()) {
                break;
            }
            // The native callback may run ahead of a queued timer or stop.
            if (io_.stop_.stop_requested() || !io_.worker_.accepting()) {
                failure_.emplace(response_file_failure::read_not_completed(blocking_status::cancelled));
                co_return false;
            }
            if (deadline.expired()) {
                failure_.emplace(response_file_failure::read_not_completed(blocking_status::timed_out));
                co_return false;
            }
            if (reader.error_) {
                if (reader.error_ == std::errc::interrupted) {
                    continue;
                }
                if (reader.unsupported()) {
                    native_disabled_ = true;
                    break;
                }
                state_.error_ = reader.error_;
                co_return settle_read();
            }
            if (reader.count_ == 0) {
                state_.error_ = std::make_error_code(std::errc::state_not_recoverable);
                co_return settle_read();
            }
            state_.position_ += reader.count_;
            state_.filled_ += reader.count_;
        }
        if (guard.interrupted()) {
            failure_.emplace(response_file_failure::read_not_completed(guard.cause() == operation_abort_cause::timed_out ? blocking_status::timed_out : blocking_status::cancelled));
            co_return false;
        }
        state_.input_ = std::move(reader.input_);
        state_.buffer_ = std::move(reader.buffer_);
    } catch (const std::system_error& error) {
        // A pre-expired deadline or pre-cancelled token rejects guard setup.
        if (error.code() != std::errc::timed_out && error.code() != std::errc::operation_canceled) {
            throw;
        }
        failure_.emplace(response_file_failure::read_not_completed(error.code() == std::errc::timed_out ? blocking_status::timed_out : blocking_status::cancelled));
        co_return false;
    }
    if (state_.filled_ < bytes || (completes_range && state_.identity_.requires_validation())) {
        co_return co_await fill_offloaded(bytes, completes_range, deadline);
    }
    co_return true;
}
#endif

task<bool> response_file_source::fill_offloaded(std::size_t bytes, bool completes_range, operation_deadline deadline) {
    auto result = co_await run_blocking(io_.worker_, [state = std::move(state_), bytes, completes_range]() mutable {
        read_ahead(state, bytes, completes_range);
        return std::move(state);
    }, {.timeout_ = deadline.timeout(), .stop_token_ = io_.stop_});
    if (result.failed()) {
        // A throwing read retired its owned state on the pool thread.
        failure_.emplace(response_file_failure::read_threw(result.error()));
        co_return false;
    }
    if (!result.completed()) {
        // The state (handle and buffer) stayed with the abandoned operation.
        failure_.emplace(response_file_failure::read_not_completed(result.status()));
        co_return false;
    }
    state_ = std::move(result).take_value();
    co_return settle_read();
}

std::variant<bool, task<bool>> response_file_source::open_first() {
    if (first_file_opened_) {
        return !failure_;
    }
    first_file_opened_ = true;
    for (auto index = next_segment_; index < segment_count_; ++index) {
        if (const auto segment = response_.body_segment(index); const auto* external = segment.external()) {
            if (const auto file = extract_response_file_view(*external)) {
                select_file(*file);
                if (index == next_segment_) {
                    ++next_segment_;
                    range_remaining_ = file->length();
                }
                return fill(0, file->length() == 0);
            }
        }
    }
    return true;
}

#if defined(__linux__)
std::optional<response_file_source::native_range> response_file_source::pending_native_range(std::size_t max_bytes) const noexcept {
    if (range_remaining_ == 0) {
        return std::nullopt;
    }
    auto length = (std::min<std::uint64_t>)(range_remaining_, max_bytes);
    // As for TransmitFile, require a fresh check of the framing snapshot
    // after all but the last byte, before releasing the full Content-Length.
    if (length == range_remaining_ && length > 1 && state_.identity_.requires_validation()) {
        --length;
    }
    return native_range{state_.input_.get(), state_.position_, static_cast<std::size_t>(length), state_.identity_, state_.size_};
}

void response_file_source::consume_native(std::size_t bytes) noexcept {
    state_.position_ += bytes;
    range_remaining_ -= bytes;
}
#endif

task<response_body_chunk> response_file_source::next(std::size_t max_bytes, operation_deadline deadline) {
    // A body that opens with in-memory bytes (a multipart boundary) still has
    // its first file range validated before anything is yielded. A body that
    // opens with a file validates it on the read that yields its first chunk.
    if (!first_file_opened_ && next_segment_ < segment_count_ && !response_.body_segment(next_segment_).is_external()) {
        auto opened = open_first();
        const auto* ready = std::get_if<bool>(&opened);
        if (!(ready != nullptr ? *ready : co_await std::move(std::get<task<bool>>(opened)))) {
            co_return response_body_chunk::failed();
        }
    }
    first_file_opened_ = true;
    for (;;) {
        if (range_remaining_ != 0) {
            const auto bytes = static_cast<std::size_t>((std::min<std::uint64_t>)((std::min)(max_bytes, response_file_read_ahead_bytes), range_remaining_));
            auto filled = fill(bytes, bytes == range_remaining_, deadline);
            const auto* ready = std::get_if<bool>(&filled);
            if (!(ready != nullptr ? *ready : co_await std::move(std::get<task<bool>>(filled)))) {
                co_return response_body_chunk::failed();
            }
            range_remaining_ -= bytes;
            co_return response_body_chunk::data(std::string_view(state_.buffer_.data(), bytes));
        }
        if (next_segment_ >= segment_count_) {
            co_return response_body_chunk::end();
        }
        const auto segment = response_.body_segment(next_segment_++);
        if (const auto* external = segment.external()) {
            const auto file = extract_response_file_view(*external);
            if (!file) {
                failure_.emplace(response_file_failure::read_failed(std::make_error_code(std::errc::invalid_argument)));
                co_return response_body_chunk::failed();
            }
            select_file(*file);
            range_remaining_ = file->length();
            // Empty files still complete a range: validate their snapshot
            // through the same owned I/O state before releasing the head.
            if (range_remaining_ == 0) {
                auto filled = fill(0, true, deadline);
                const auto* ready = std::get_if<bool>(&filled);
                if (!(ready != nullptr ? *ready : co_await std::move(std::get<task<bool>>(filled)))) {
                    co_return response_body_chunk::failed();
                }
            }
            continue;
        }
        if (const auto bytes = segment.text(); !bytes.empty()) {
            co_return response_body_chunk::data(bytes, segment.shared());
        }
    }
}

task<bool> response_file_source::validate_empty_tail() {
    // A cancelled read may leave the entire read state with a pool job.
    // Keep the last payload here; empty ranges need no read buffer.
    auto payload = std::move(state_.buffer_);
    const auto tail = co_await next();
    state_.buffer_ = std::move(payload);
    if (tail.kind() == response_body_chunk::kind_type::data) {
        throw std::logic_error("response source exceeds its framed length");
    }
    co_return tail.kind() == response_body_chunk::kind_type::end;
}

std::string_view response_file_source::take_next_memory() noexcept {
    if (range_remaining_ != 0 || next_segment_ >= segment_count_) {
        return {};
    }
    const auto bytes = response_.body_segment(next_segment_).text();
    if (!bytes.empty()) {
        ++next_segment_;
    }
    return bytes;
}

void response_file_source::release_buffer() noexcept {
    state_.buffer_.reset();
}

bool response_file_source::file_io_pending() const noexcept {
    return range_remaining_ != 0 || (next_segment_ < segment_count_ && response_.body_segment(next_segment_).is_external());
}

bool response_file_source::file_bytes_pending() const noexcept {
    if (range_remaining_ != 0) {
        return true;
    }
    // next() validates an empty file range without reading it and skips
    // empty in-memory segments.
    for (auto index = next_segment_; index < segment_count_; ++index) {
        const auto segment = response_.body_segment(index);
        if (const auto* external = segment.external()) {
            if (external->length_ != 0) {
                return true;
            }
        } else if (!segment.bytes().empty()) {
            return false;
        }
    }
    return false;
}

}  // namespace ruvia::detail
