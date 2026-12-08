#include "response_file.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <new>
#include <string_view>
#include <system_error>
#include <utility>

#if defined(__unix__)
#include <fcntl.h>
#if defined(__linux__)
#include <sys/syscall.h>
#include <unistd.h>
#endif
#endif

#include "ruvia/blocking_pool.h"
#include "ruvia/http_error.h"
#include "ruvia/http_response.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

namespace ruvia::detail {

namespace {

#if defined(__unix__)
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

#if defined(__unix__)
native_file_descriptor open_native_file_beneath(int directory, const http_native_path_char_type* relative, std::error_code& ec) noexcept {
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
    // ENOSYS disables later probes; this is only a hint, not a publication
    // barrier for any other data. Both paths enforce the same restrictions.
    static constinit std::atomic<bool> native_openat2_available{true};
    if (native_openat2_available.load(std::memory_order_relaxed)) {
        const native_open_how how{.flags_ = static_cast<std::uint64_t>(native_file_open_flags | O_NOFOLLOW), .mode_ = 0, .resolve_ = native_resolve_beneath | native_resolve_no_symlinks | native_resolve_no_magiclinks};
        const auto opened = ::syscall(SYS_openat2, directory, relative, &how, sizeof(how));
        if (opened >= 0) {
            ec = {};
            return native_file_descriptor(static_cast<int>(opened));
        }
        // ENOSYS: kernel before 5.6; EPERM: a seccomp filter that refuses the
        // syscall.
        if (errno == ENOSYS) {
            native_openat2_available.store(false, std::memory_order_relaxed);
        } else if (errno != EPERM) {
            ec = last_native_file_error();
            return native_file_descriptor();
        }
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

std::exception_ptr response_file_failure::response_error() const {
    if (unavailable_) {
        return std::make_exception_ptr(http_error({.status_ = ruvia::http_status::service_unavailable, .code_ = "file_read_unavailable", .message_ = "file could not be read in time"}));
    }
    return std::make_exception_ptr(http_error({.status_ = ruvia::http_status::internal_server_error, .code_ = "file_read_failed", .message_ = "file could not be read"}));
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

// The path travels with the state to the pool thread, so it lives in the
// synchronized process resource.
response_file_source::read_state::read_state() = default;

response_file_source::response_file_source(const http_response& response, response_file_io io) :
    response_(response),
    io_(std::move(io)),
    segment_count_(response.body_segment_count()) {}

void response_file_source::select_file(http_response_file_view file) {
    // Multipart byte ranges name the same file view: keep its validated
    // handle and only reposition.
    if (current_path_ != file.native_path_c_str() || state_.identity_ != file.identity() || state_.size_ != file.size()) {
        const auto* const opened = file.opened_file();
        if (opened == nullptr) {
            state_.path_.assign(file.native_path_c_str());
        } else {
            http_native_path_string_type().swap(state_.path_);
        }
        current_path_ = file.native_path_c_str();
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

std::variant<bool, task<bool>> response_file_source::fill(std::size_t bytes, bool completes_range) {
    if (!settle_read()) {
        return false;
    }
    state_.filled_ = 0;
#if defined(__linux__)
    // A validated handle first takes what the page cache already holds; only
    // a remainder waits on the pool.
    if (bytes != 0 && state_.validated_) {
        state_.filled_ = read_native_file_cached(state_.input_.get(), state_.position_, state_.buffer_.prepare(bytes), bytes, state_.cached_read_supported_);
        state_.position_ += state_.filled_;
        if (state_.filled_ == bytes) {
            if (completes_range) {
                state_.error_ = validate_native_file(state_.input_.get(), state_.identity_, state_.size_);
            }
            return settle_read();
        }
    }
#endif
    return fill_offloaded(bytes, completes_range);
}

task<bool> response_file_source::fill_offloaded(std::size_t bytes, bool completes_range) {
    auto result = co_await run_blocking(io_.worker_, [state = std::move(state_), bytes, completes_range]() mutable {
        read_ahead(state, bytes, completes_range);
        return std::move(state);
    }, {.timeout_ = io_.timeout_, .stop_token_ = io_.stop_});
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
        if (const auto segment = response_.body_segment(index); segment.file_) {
            select_file(*segment.file_);
            return fill(0, segment.file_->length() == 0);
        }
    }
    return true;
}

task<response_body_chunk> response_file_source::next(std::size_t max_bytes) {
    // A body that opens with in-memory bytes (a multipart boundary) still has
    // its first file range validated before anything is yielded. A body that
    // opens with a file validates it on the read that yields its first chunk.
    if (!first_file_opened_ && next_segment_ < segment_count_ && !response_.body_segment(next_segment_).file_) {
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
            auto filled = fill(bytes, bytes == range_remaining_);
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
        if (segment.file_) {
            select_file(*segment.file_);
            range_remaining_ = segment.file_->length();
            // Empty files still complete a range: validate their snapshot
            // through the same owned I/O state before releasing the head.
            if (range_remaining_ == 0) {
                auto filled = fill(0, true);
                const auto* ready = std::get_if<bool>(&filled);
                if (!(ready != nullptr ? *ready : co_await std::move(std::get<task<bool>>(filled)))) {
                    co_return response_body_chunk::failed();
                }
            }
            continue;
        }
        if (!segment.bytes_.empty()) {
            co_return response_body_chunk::data(segment.bytes_);
        }
    }
}

void response_file_source::release_buffer() noexcept {
    state_.buffer_.reset();
}

bool response_file_source::file_bytes_pending() const noexcept {
    if (range_remaining_ != 0) {
        return true;
    }
    // next() validates an empty file range without reading it and skips
    // empty in-memory segments.
    for (auto index = next_segment_; index < segment_count_; ++index) {
        const auto segment = response_.body_segment(index);
        if (segment.file_) {
            if (segment.file_->length() != 0) {
                return true;
            }
        } else if (!segment.bytes_.empty()) {
            return false;
        }
    }
    return false;
}

}  // namespace ruvia::detail
