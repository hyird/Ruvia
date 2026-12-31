#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <exception>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>

#include "ruvia/blocking_pool.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/context_response.h"
#include "ruvia/http_content_length.h"
#include "ruvia/http_error.h"
#include "ruvia/http_range.h"
#include "ruvia/http_response.h"
#include "ruvia/operation_options.h"
#include "ruvia/outbound_bytes.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"

#if defined(__unix__) || defined(__APPLE__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#if defined(__linux__)
#include <linux/fs.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#endif
#elif defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
// windows.h would otherwise pull in winsock.h, which conflicts with Asio's winsock2.h.
#include <windows.h>
#else
#error "ruvia-web file responses need POSIX file descriptors or Windows file handles"
#endif

// Native file I/O behind file response bodies: owning descriptors, opens that
// stay beneath a static root, identity snapshots, positional reads, and the
// worker-affine reader every transport streams file bodies from.
namespace ruvia {

struct http_file_slice final {
    http_content_length size_{0};
    http_content_length offset_{0};
    http_content_length length_{0};
};

// Runtime-supplied identity of the file whose metadata was used to frame a
// response. Validated after opening the actual file handle.
class http_response_file_identity final {
public:
    [[nodiscard]] static constexpr http_response_file_identity unchecked() noexcept {
        return http_response_file_identity({}, 0, false);
    }

    [[nodiscard]] static constexpr http_response_file_identity checked(std::array<std::uint64_t, 4> words, std::uint64_t modified_token = 0) noexcept {
        return http_response_file_identity(words, modified_token, true);
    }

    [[nodiscard]] constexpr bool requires_validation() const noexcept {
        return checked_;
    }
    [[nodiscard]] constexpr const std::array<std::uint64_t, 4>& words() const& noexcept RUVIA_LIFETIMEBOUND {
        return words_;
    }
    [[nodiscard]] constexpr const std::array<std::uint64_t, 4>& words() const&& = delete;
    [[nodiscard]] constexpr std::uint64_t modified_token() const noexcept {
        return modified_token_;
    }

    friend constexpr bool operator==(const http_response_file_identity&, const http_response_file_identity&) noexcept = default;

private:
    constexpr http_response_file_identity(std::array<std::uint64_t, 4> words, std::uint64_t modified_token, bool checked) noexcept :
        words_(words),
        modified_token_(modified_token),
        checked_(checked) {}

    std::array<std::uint64_t, 4> words_{};
    std::uint64_t modified_token_{0};
    bool checked_{false};
};

// An open native file a runtime already framed a response from, carried inside
// http_external_body::payload_ so the transport sends from that same descriptor
// instead of resolving the path again.
class http_response_file_descriptor final {
public:
    using native_type = std::uintptr_t;
    using release_type = void (*)(native_type) noexcept;

    constexpr http_response_file_descriptor() noexcept = default;
    constexpr http_response_file_descriptor(native_type native_value, release_type release) noexcept :
        native_(native_value),
        release_(release) {}

    http_response_file_descriptor(const http_response_file_descriptor&) = delete;
    http_response_file_descriptor& operator=(const http_response_file_descriptor&) = delete;

    constexpr http_response_file_descriptor(http_response_file_descriptor&& other) noexcept :
        native_(std::exchange(other.native_, native_type{})),
        release_(std::exchange(other.release_, nullptr)) {}

    http_response_file_descriptor& operator=(http_response_file_descriptor&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        http_response_file_descriptor retired(std::move(other));
        std::swap(native_, retired.native_);
        std::swap(release_, retired.release_);
        return *this;
    }

    ~http_response_file_descriptor() {
        reset();
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return release_ != nullptr;
    }

    [[nodiscard]] constexpr native_type native() const noexcept {
        return native_;
    }

private:
    void reset() noexcept {
        if (release_ != nullptr) {
            std::exchange(release_, nullptr)(std::exchange(native_, native_type{}));
        }
    }

    native_type native_{};
    release_type release_{nullptr};
};

// Read-only descriptor for a response file slice. Its path and opened handle
// are borrowed from the owning response_file_payload.
class http_response_file_view final {
public:
    constexpr http_response_file_view(const http_native_path_char* native_path, http_file_slice slice, http_response_file_identity identity, const http_response_file_descriptor* opened = nullptr) noexcept :
        native_path_(native_path),
        opened_(opened != nullptr && *opened ? opened : nullptr),
        size_(slice.size_.value()),
        offset_(slice.offset_.value()),
        length_(slice.length_.value()),
        identity_(identity) {}

    [[nodiscard]] constexpr const http_native_path_char* native_path_c_str() const noexcept {
        return native_path_;
    }
    [[nodiscard]] constexpr http_native_path_view native_path() const noexcept {
        return native_path_ != nullptr ? http_native_path_view(native_path_) : http_native_path_view{};
    }
    [[nodiscard]] constexpr std::uint64_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] constexpr std::uint64_t offset() const noexcept {
        return offset_;
    }
    [[nodiscard]] constexpr std::uint64_t length() const noexcept {
        return length_;
    }
    [[nodiscard]] constexpr http_response_file_identity identity() const noexcept {
        return identity_;
    }
    [[nodiscard]] constexpr const http_response_file_descriptor* opened_file() const noexcept {
        return opened_;
    }

private:
    const http_native_path_char* native_path_;
    const http_response_file_descriptor* opened_;
    std::uint64_t size_;
    std::uint64_t offset_;
    std::uint64_t length_;
    http_response_file_identity identity_;
};

}  // namespace ruvia

namespace ruvia::detail {

// Concrete driver payload stored inside http_external_body::payload_ for
// file-backed responses and multipart/byteranges file segments.
struct response_file_handle final {
    http_native_path_string native_path_;
    std::uint64_t size_{0};
    http_response_file_identity identity_{http_response_file_identity::unchecked()};
    http_response_file_descriptor opened_;
};

struct response_file_payload final {
    std::shared_ptr<const response_file_handle> file_;
    std::uint64_t offset_{0};
    std::uint64_t length_{0};

    [[nodiscard]] http_response_file_view view() const noexcept {
        return http_response_file_view(file_->native_path_.c_str(), {.size_ = http_content_length(file_->size_), .offset_ = http_content_length(offset_), .length_ = http_content_length(length_)}, file_->identity_, &file_->opened_);
    }
};

inline void validate_response_file_path(http_native_path_view file) {
    if (file.empty() || file.find(http_native_path_char{}) != http_native_path_view::npos) {
        throw std::invalid_argument("file response path must be nonempty and contain no NUL");
    }
}

[[nodiscard]] inline http_external_body make_response_file_external_body(http_native_path_string path, http_file_slice slice, http_response_file_identity identity, http_response_file_descriptor opened = {}) {
    validate_response_file_path(path);
    if (slice.offset_.value() > slice.size_.value() || slice.length_.value() > slice.size_.value() - slice.offset_.value()) {
        throw std::invalid_argument("file response byte range is outside the file");
    }
    auto handle = std::make_shared<response_file_handle>(response_file_handle{
        .native_path_ = std::move(path),
        .size_ = slice.size_.value(),
        .identity_ = identity,
        .opened_ = std::move(opened),
    });
    auto payload = std::make_shared<const response_file_payload>(response_file_payload{
        .file_ = std::move(handle),
        .offset_ = slice.offset_.value(),
        .length_ = slice.length_.value(),
    });
    return http_external_body{.length_ = slice.length_.value(), .payload_ = std::move(payload)};
}

[[nodiscard]] inline response_body_sequence make_multipart_file_body_sequence(http_native_path_string path, http_content_length size, http_response_file_identity identity, http_multipart_byte_range_plan&& plan, http_response_file_descriptor opened = {}) {
    validate_response_file_path(path);
    const auto segments = plan.segments();
    if (segments.empty()) {
        throw std::invalid_argument("multipart response plan must contain segments");
    }
    for (const auto& item : segments) {
        if (item.kind_ == http_multipart_byte_range_plan::segment_kind::file && (item.file_offset_ > size.value() || item.file_length_ > size.value() - item.file_offset_)) {
            throw std::invalid_argument("multipart response file segment is out of range");
        }
    }
    auto handle = std::make_shared<response_file_handle>(response_file_handle{
        .native_path_ = std::move(path),
        .size_ = size.value(),
        .identity_ = identity,
        .opened_ = std::move(opened),
    });
    const shared_bytes metadata(std::make_shared<const std::string>(plan.metadata()));
    response_body_sequence sequence;
    for (const auto& item : segments) {
        if (item.kind_ == http_multipart_byte_range_plan::segment_kind::metadata) {
            sequence.append_shared(metadata, item.metadata_offset_, item.metadata_length_);
        } else {
            auto payload = std::make_shared<const response_file_payload>(response_file_payload{
                .file_ = handle,
                .offset_ = item.file_offset_,
                .length_ = item.file_length_,
            });
            sequence.append_external(http_external_body{.length_ = item.file_length_, .payload_ = std::move(payload)});
        }
    }
    return sequence;
}

[[nodiscard]] inline std::optional<http_response_file_view> extract_response_file_view(const http_external_body_segment& segment) noexcept {
    if (segment.payload_ == nullptr) {
        return std::nullopt;
    }
    return static_cast<const response_file_payload*>(segment.payload_)->view();
}

[[nodiscard]] inline std::optional<http_response_file_view> response_file_view_from(const http_response& response) noexcept {
    if (const auto* external = response.external_body(); external != nullptr && external->payload_ != nullptr) {
        return static_cast<const response_file_payload*>(external->payload_.get())->view();
    }
    return std::nullopt;
}

struct response_file_snapshot final {
    http_response_file_identity identity_{http_response_file_identity::unchecked()};
    std::uint64_t size_{0};
    std::uint64_t modified_token_{0};
    std::time_t modified_seconds_{0};
};

// One open handle plus the metadata read from it. context::file frames the
// response from this snapshot and hands the same handle to the transport.
struct opened_response_file final {
    http_response_file_descriptor descriptor_;
    response_file_snapshot snapshot_;
};

inline constexpr std::uint64_t windows_to_unix_epoch100ns = UINT64_C(116444736000000000);
inline constexpr std::uint64_t windows_file_time_ticks_per_second = UINT64_C(10000000);

// FILETIME is 100ns ticks from 1601-01-01. Floor fractional seconds, including
// times before 1970; do not collapse them to the Unix epoch.
[[nodiscard]] inline std::time_t unix_seconds_from_windows_file_time_ticks(std::uint64_t ticks) noexcept {
    if (ticks < windows_to_unix_epoch100ns) {
        const auto before_epoch = windows_to_unix_epoch100ns - ticks;
        return -static_cast<std::time_t>(before_epoch / windows_file_time_ticks_per_second) - static_cast<std::time_t>(before_epoch % windows_file_time_ticks_per_second != 0);
    }
    return static_cast<std::time_t>((ticks - windows_to_unix_epoch100ns) / windows_file_time_ticks_per_second);
}

#if !defined(_WIN32)
using native_file_type = int;

class native_file_descriptor final {
public:
    explicit native_file_descriptor(int fd = -1) noexcept :
        fd_(fd) {}

    ~native_file_descriptor() {
        reset();
    }

    native_file_descriptor(const native_file_descriptor&) = delete;
    native_file_descriptor& operator=(const native_file_descriptor&) = delete;

    native_file_descriptor(native_file_descriptor&& other) noexcept :
        fd_(std::exchange(other.fd_, -1)) {}

    native_file_descriptor& operator=(native_file_descriptor&& other) noexcept {
        if (this != &other) {
            reset();
            fd_ = std::exchange(other.fd_, -1);
        }
        return *this;
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return fd_ >= 0;
    }

    [[nodiscard]] int get() const noexcept {
        return fd_;
    }

    [[nodiscard]] int release() noexcept {
        return std::exchange(fd_, -1);
    }

    void reset() noexcept {
        if (fd_ >= 0) {
            ::close(fd_);
        }
        fd_ = -1;
    }

private:
    int fd_;
};

[[nodiscard]] inline std::error_code last_native_file_error() noexcept {
    return std::error_code(errno, std::system_category());
}

[[nodiscard]] inline response_file_snapshot snapshot_native_file(int fd, std::error_code& ec) noexcept {
    struct stat status{};
    if (::fstat(fd, &status) != 0) {
        ec = last_native_file_error();
        return {};
    }
    if (!S_ISREG(status.st_mode) || status.st_size < 0) {
        ec = std::make_error_code(std::errc::not_supported);
        return {};
    }
#if defined(__APPLE__)
    const auto modified = status.st_mtimespec;
    const auto changed = status.st_ctimespec;
#else
    const auto modified = status.st_mtim;
    const auto changed = status.st_ctim;
#endif
    const auto modified_token = static_cast<std::uint64_t>(modified.tv_sec) * UINT64_C(1000000000) + static_cast<std::uint64_t>(modified.tv_nsec);
    const std::array<std::uint64_t, 4> words{static_cast<std::uint64_t>(status.st_dev), static_cast<std::uint64_t>(status.st_ino), static_cast<std::uint64_t>(changed.tv_sec), static_cast<std::uint64_t>(changed.tv_nsec)};
    ec = {};
    return response_file_snapshot{http_response_file_identity::checked(words, modified_token), static_cast<std::uint64_t>(status.st_size), modified_token, static_cast<std::time_t>(modified.tv_sec)};
}

// O_NONBLOCK keeps a FIFO (or another special file swapped in for a regular
// one) from blocking the worker in open() before the same-handle fstat rejects
// it; it has no effect on reads from a regular file.
inline constexpr int native_file_open_flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK;

// The one open of a file by path; every response, index and read handle
// starts here.
[[nodiscard]] inline native_file_descriptor open_native_file(const http_native_path_char* path, std::error_code& ec) noexcept {
    native_file_descriptor input(::open(path, native_file_open_flags));
    ec = input ? std::error_code{} : last_native_file_error();
    return input;
}

inline void close_response_file_descriptor(http_response_file_descriptor::native_type value) noexcept {
    ::close(static_cast<int>(value));
}

[[nodiscard]] inline int borrowed_native_file(const http_response_file_descriptor& descriptor) noexcept {
    return static_cast<int>(descriptor.native());
}

[[nodiscard]] inline http_response_file_descriptor adopt_response_file_descriptor(native_file_descriptor input) noexcept {
    return http_response_file_descriptor(static_cast<http_response_file_descriptor::native_type>(input.release()), &close_response_file_descriptor);
}

// An independent handle to the same open file, so a read state that outlives
// the response (an abandoned pool read) never borrows the response's handle.
// Reads are positional, so the shared file offset is never relied on.
[[nodiscard]] inline native_file_descriptor duplicate_native_file(const http_response_file_descriptor& descriptor, std::error_code& ec) noexcept {
    native_file_descriptor duplicate(::fcntl(borrowed_native_file(descriptor), F_DUPFD_CLOEXEC, 0));
    ec = duplicate ? std::error_code{} : last_native_file_error();
    return duplicate;
}

#if defined(O_PATH)
inline constexpr int native_directory_open_flags = O_PATH | O_DIRECTORY | O_CLOEXEC;
#else
inline constexpr int native_directory_open_flags = O_RDONLY | O_DIRECTORY | O_CLOEXEC;
#endif

// A directory handle that later opens resolve entries against, so a request
// walks only the path below it instead of the whole absolute path.
[[nodiscard]] inline native_file_descriptor open_native_directory(const http_native_path_char* path, std::error_code& ec) noexcept {
    native_file_descriptor directory(::open(path, native_directory_open_flags));
    ec = directory ? std::error_code{} : last_native_file_error();
    return directory;
}

// The filesystem instance of a directory: device and inode.
struct native_directory_identity final {
    std::uint64_t device_{0};
    std::uint64_t inode_{0};

    friend bool operator==(const native_directory_identity&, const native_directory_identity&) = default;
};

[[nodiscard]] inline native_directory_identity native_directory_identity_of(const struct stat& status, std::error_code& ec) noexcept {
    if (!S_ISDIR(status.st_mode)) {
        ec = std::make_error_code(std::errc::not_a_directory);
        return {};
    }
    ec = {};
    return {static_cast<std::uint64_t>(status.st_dev), static_cast<std::uint64_t>(status.st_ino)};
}

[[nodiscard]] inline native_directory_identity native_directory_handle_identity(int directory, std::error_code& ec) noexcept {
    struct stat status{};
    if (::fstat(directory, &status) != 0) {
        ec = last_native_file_error();
        return {};
    }
    return native_directory_identity_of(status, ec);
}

[[nodiscard]] inline native_directory_identity native_directory_path_identity(const http_native_path_char* path, std::error_code& ec) noexcept {
    struct stat status{};
    if (::stat(path, &status) != 0) {
        ec = last_native_file_error();
        return {};
    }
    return native_directory_identity_of(status, ec);
}

// Opens `relative` below `directory` without following a symlink in any
// component and without leaving `directory`: an index never records a
// symlink, so a path that now resolves through one was swapped after it was
// indexed and is refused. The handle is not validated here: the caller
// snapshots it (index) or checks it against the indexed identity (response).
[[nodiscard]] native_file_descriptor open_native_file_beneath(int directory, const http_native_path_char* relative, std::error_code& ec) noexcept;

// Reads exactly `size` bytes at `offset` without moving the descriptor's file
// position, so a handle shared by several ranges needs no seek. A file that
// ends early is shorter than the snapshot it was framed from: it changed.
[[nodiscard]] inline std::error_code read_native_file_at(int fd, std::uint64_t offset, char* output, std::size_t size) noexcept {
    while (size != 0) {
        if (!std::in_range<off_t>(offset)) {
            return std::make_error_code(std::errc::value_too_large);
        }
        const auto count = ::pread(fd, output, size, static_cast<off_t>(offset));
        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            return last_native_file_error();
        }
        if (count == 0) {
            return std::make_error_code(std::errc::state_not_recoverable);
        }
        output += count;
        offset += static_cast<std::uint64_t>(count);
        size -= static_cast<std::size_t>(count);
    }
    return {};
}

#if defined(__linux__)
// Reads only bytes already in the page cache (RWF_NOWAIT), never waiting for
// the disk; 0 when none are. A kernel without RWF_NOWAIT clears `supported`.
[[nodiscard]] inline std::size_t read_native_file_cached(int fd, std::uint64_t offset, char* output, std::size_t size, bool& supported) noexcept {
#if defined(SYS_preadv2) && defined(RWF_NOWAIT)
    if (!supported || offset > static_cast<std::uint64_t>((std::numeric_limits<off_t>::max)())) {
        return 0;
    }
    iovec buffer{output, size};
    // The kernel ABI splits the offset into unsigned longs; on 64-bit ABIs the
    // high word is zero.
    const auto low = static_cast<unsigned long>(offset);
    unsigned long high = 0;
    if constexpr (sizeof(unsigned long) < sizeof(offset)) {
        high = static_cast<unsigned long>(offset >> 32);
    }
    const auto count = ::syscall(SYS_preadv2, fd, &buffer, 1UL, low, high, RWF_NOWAIT);
    if (count < 0) {
        if (errno == ENOSYS || errno == EOPNOTSUPP || errno == EINVAL || errno == EPERM) {
            supported = false;
        }
        return 0;
    }
    return static_cast<std::size_t>(count);
#else
    static_cast<void>(fd);
    static_cast<void>(offset);
    static_cast<void>(output);
    static_cast<void>(size);
    supported = false;
    return 0;
#endif
}
#endif
#else
using native_file_type = HANDLE;

class native_file_descriptor final {
public:
    explicit native_file_descriptor(HANDLE descriptor = INVALID_HANDLE_VALUE) noexcept :
        descriptor_(descriptor) {}

    ~native_file_descriptor() {
        reset();
    }

    native_file_descriptor(const native_file_descriptor&) = delete;
    native_file_descriptor& operator=(const native_file_descriptor&) = delete;

    native_file_descriptor(native_file_descriptor&& other) noexcept :
        descriptor_(std::exchange(other.descriptor_, INVALID_HANDLE_VALUE)) {}

    native_file_descriptor& operator=(native_file_descriptor&& other) noexcept {
        if (this != &other) {
            reset();
            descriptor_ = std::exchange(other.descriptor_, INVALID_HANDLE_VALUE);
        }
        return *this;
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return descriptor_ != INVALID_HANDLE_VALUE;
    }

    [[nodiscard]] HANDLE get() const noexcept {
        return descriptor_;
    }

    [[nodiscard]] HANDLE release() noexcept {
        return std::exchange(descriptor_, INVALID_HANDLE_VALUE);
    }

    void reset() noexcept {
        if (descriptor_ != INVALID_HANDLE_VALUE) {
            ::CloseHandle(descriptor_);
        }
        descriptor_ = INVALID_HANDLE_VALUE;
    }

private:
    HANDLE descriptor_;
};

[[nodiscard]] inline std::error_code last_native_file_error() noexcept {
    return std::error_code(static_cast<int>(::GetLastError()), std::system_category());
}

[[nodiscard]] inline std::uint64_t windows_file_time_token(LARGE_INTEGER value) noexcept {
    return static_cast<std::uint64_t>(value.QuadPart);
}

[[nodiscard]] inline std::time_t windows_file_time_seconds(LARGE_INTEGER value) noexcept {
    return unix_seconds_from_windows_file_time_ticks(windows_file_time_token(value));
}

[[nodiscard]] inline response_file_snapshot snapshot_native_file(HANDLE descriptor, std::error_code& ec) noexcept {
    if (::GetFileType(descriptor) != FILE_TYPE_DISK) {
        ec = std::make_error_code(std::errc::not_supported);
        return {};
    }
    FILE_ID_INFO id{};
    FILE_STANDARD_INFO standard{};
    FILE_BASIC_INFO basic{};
    if (::GetFileInformationByHandleEx(descriptor, FileIdInfo, &id, sizeof(id)) == 0 || ::GetFileInformationByHandleEx(descriptor, FileStandardInfo, &standard, sizeof(standard)) == 0 || ::GetFileInformationByHandleEx(descriptor, FileBasicInfo, &basic, sizeof(basic)) == 0) {
        ec = last_native_file_error();
        return {};
    }
    if (standard.Directory != FALSE || standard.EndOfFile.QuadPart < 0) {
        ec = std::make_error_code(std::errc::not_supported);
        return {};
    }
    std::uint64_t file_id_low = 0;
    std::uint64_t file_id_high = 0;
    static_assert(sizeof(id.FileId.Identifier) == 16);
    std::memcpy(&file_id_low, id.FileId.Identifier, sizeof(file_id_low));
    std::memcpy(&file_id_high, id.FileId.Identifier + sizeof(file_id_low), sizeof(file_id_high));
    const auto modified_token = windows_file_time_token(basic.LastWriteTime);
    const std::array<std::uint64_t, 4> words{static_cast<std::uint64_t>(id.VolumeSerialNumber), file_id_low, file_id_high, windows_file_time_token(basic.ChangeTime)};
    ec = {};
    return response_file_snapshot{http_response_file_identity::checked(words, modified_token), static_cast<std::uint64_t>(standard.EndOfFile.QuadPart), modified_token, windows_file_time_seconds(basic.LastWriteTime)};
}

// FILE_SHARE_DELETE lets a served file be renamed or replaced while a handle
// to it stays open, as POSIX allows.
inline constexpr DWORD native_file_share_mode = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
inline constexpr DWORD native_file_open_flags = FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN | SECURITY_SQOS_PRESENT | SECURITY_ANONYMOUS;

// The one open of a file by path; every response, index and read handle
// starts here.
[[nodiscard]] inline native_file_descriptor open_native_file(const http_native_path_char* path, std::error_code& ec) noexcept {
    native_file_descriptor input(::CreateFileW(path, GENERIC_READ, native_file_share_mode, nullptr, OPEN_EXISTING, native_file_open_flags, nullptr));
    ec = input ? std::error_code{} : last_native_file_error();
    return input;
}

inline void close_response_file_descriptor(http_response_file_descriptor::native_type value) noexcept {
    ::CloseHandle(reinterpret_cast<HANDLE>(value));
}

[[nodiscard]] inline HANDLE borrowed_native_file(const http_response_file_descriptor& descriptor) noexcept {
    return reinterpret_cast<HANDLE>(descriptor.native());
}

[[nodiscard]] inline http_response_file_descriptor adopt_response_file_descriptor(native_file_descriptor input) noexcept {
    return http_response_file_descriptor(reinterpret_cast<http_response_file_descriptor::native_type>(input.release()), &close_response_file_descriptor);
}

// An independent handle to the same open file, so a read state that outlives
// the response (an abandoned pool read) never borrows the response's handle.
// Reads carry their offset, so the shared file pointer is never relied on.
[[nodiscard]] inline native_file_descriptor duplicate_native_file(const http_response_file_descriptor& descriptor, std::error_code& ec) noexcept {
    HANDLE duplicate = nullptr;
    if (::DuplicateHandle(::GetCurrentProcess(), borrowed_native_file(descriptor), ::GetCurrentProcess(), &duplicate, 0, FALSE, DUPLICATE_SAME_ACCESS) == 0) {
        ec = last_native_file_error();
        return native_file_descriptor();
    }
    ec = {};
    return native_file_descriptor(duplicate);
}

// Reads exactly `size` bytes at `offset`. A synchronous handle honours the
// OVERLAPPED offset and completes inline, so ranges sharing a handle need no
// seek. A file that ends early is shorter than the snapshot it was framed
// from: it changed.
[[nodiscard]] inline std::error_code read_native_file_at(HANDLE descriptor, std::uint64_t offset, char* output, std::size_t size) noexcept {
    while (size != 0) {
        OVERLAPPED position{};
        position.Offset = static_cast<DWORD>(offset & UINT64_C(0xffffffff));
        position.OffsetHigh = static_cast<DWORD>(offset >> 32);
        const auto requested = static_cast<DWORD>((std::min<std::size_t>)(size, static_cast<std::size_t>(UINT32_C(0x7fffffff))));
        DWORD count = 0;
        if (::ReadFile(descriptor, output, requested, &count, &position) == 0) {
            const auto error = ::GetLastError();
            return error == ERROR_HANDLE_EOF ? std::make_error_code(std::errc::state_not_recoverable) : std::error_code(static_cast<int>(error), std::system_category());
        }
        if (count == 0) {
            return std::make_error_code(std::errc::state_not_recoverable);
        }
        output += count;
        offset += count;
        size -= count;
    }
    return {};
}
#endif

// Opens `path` once and snapshots the handle it opened.
[[nodiscard]] inline opened_response_file open_response_file(const http_native_path_char* path, std::error_code& ec) noexcept {
    auto input = open_native_file(path, ec);
    if (ec) {
        return {};
    }
    const auto snapshot = snapshot_native_file(input.get(), ec);
    if (ec) {
        return {};
    }
    return {adopt_response_file_descriptor(std::move(input)), snapshot};
}

// Whether `input` still holds the representation framed with `identity` and
// `size`. A file rewritten in place keeps its handle valid, so a handle opened
// at framing must be checked again before its bytes are sent under the framed
// validators; state_not_recoverable when it no longer matches.
[[nodiscard]] inline std::error_code validate_native_file(native_file_type input, http_response_file_identity identity, std::uint64_t size) noexcept {
    if (!identity.requires_validation()) {
        return {};
    }
    std::error_code error;
    const auto snapshot = snapshot_native_file(input, error);
    if (error) {
        return error;
    }
    if (snapshot.identity_ != identity || snapshot.size_ != size) {
        return std::make_error_code(std::errc::state_not_recoverable);
    }
    return {};
}

[[nodiscard]] inline std::error_code validate_native_file(native_file_type input, http_response_file_view file) noexcept {
    return validate_native_file(input, file.identity(), file.size());
}

// The one reader for file response bodies (a whole file, a byte range, or
// multipart/byteranges parts interleaved with in-memory boundaries) on every
// transport. HTTP/1 plain TCP can transfer a single range with sendfile on
// Linux or TransmitFile on Windows (http1_file_response_body).
//
// Opens and snapshot checks run on the blocking pool. Positional reads use
// overlapped IOCP on Windows, or Linux page-cache hits (preadv2 RWF_NOWAIT)
// backed by the bounded blocking pool. Neither path copies the
// read buffer. A worker without a pool cannot open a file body.
//
// A response framed from an open handle (context::file, static_root_snapshot) is read
// through a duplicate of that handle, so the path is never resolved again.
//
// Every file range is re-validated against its snapshot identity on the read
// that completes it, so the final bytes of a range are never released for a
// file that changed while being sent. The first file range is validated
// before anything is yielded, so a transport can answer a failure with an
// error response while its head is still unsent.

// Maximum bytes read per chunk.
inline constexpr std::size_t response_file_read_ahead_bytes = 64 * 1024;

// Where a file body's reads run and what bounds or abandons them.
struct response_file_io final {
    worker_ref worker_;
    stop_token stop_;
    // Bounds each read the response waits on. Servers pass write_timeout_: the
    // next write waits for the read. Late completions retain their own
    // storage; the response does not wait for them.
    std::optional<timeout_duration> timeout_;
};

// Why a file body could not be produced.
class response_file_failure final {
public:
    // The read ran: the open, read or snapshot validation failed with `error`.
    [[nodiscard]] static response_file_failure read_failed(std::error_code error);
    // The pool refused the work, or a stop or deadline ended the wait.
    [[nodiscard]] static response_file_failure read_not_completed(blocking_status status);
    // The read threw on the pool thread.
    [[nodiscard]] static response_file_failure read_threw(std::exception_ptr exception) noexcept;

    // The error a response whose head was not committed is answered with:
    // 503 file_read_unavailable when the read never completed, otherwise 500
    // file_read_failed. Neither names the file or the system error.
    [[nodiscard]] http_error_view response_error() const noexcept;
    // A caller awaiting the send must observe a failed read, not a short success.
    [[noreturn]] void throw_error() const;

    // The fault for the connection failure channel, or null for an expected
    // outcome: a file removed, replaced or changed since it was framed, a
    // full pool queue (counted by blocking_pool_stats), or shutdown.
    [[nodiscard]] const std::exception_ptr& fault() const& noexcept RUVIA_LIFETIMEBOUND {
        return fault_;
    }
    const std::exception_ptr& fault() const&& = delete;

private:
    response_file_failure(bool unavailable, std::exception_ptr fault) noexcept :
        fault_(std::move(fault)),
        unavailable_(unavailable) {}

    std::exception_ptr fault_;
    bool unavailable_;
};

class response_body_chunk final {
public:
    enum class kind_type : std::uint8_t {
        data,
        end,
        failed,
    };

    [[nodiscard]] static constexpr response_body_chunk data(std::string_view bytes, const shared_bytes* shared = nullptr) noexcept {
        return response_body_chunk(kind_type::data, bytes, shared);
    }

    [[nodiscard]] static constexpr response_body_chunk end() noexcept {
        return response_body_chunk(kind_type::end, {});
    }

    [[nodiscard]] static constexpr response_body_chunk failed() noexcept {
        return response_body_chunk(kind_type::failed, {});
    }

    [[nodiscard]] constexpr kind_type kind() const noexcept {
        return kind_;
    }

    // Valid until the next call to response_file_source::next() or
    // release_buffer().
    [[nodiscard]] constexpr std::string_view bytes() const noexcept {
        return bytes_;
    }

    // Borrowed from the response, never from a reusable file read buffer.
    [[nodiscard]] constexpr const shared_bytes* shared() const noexcept {
        return shared_;
    }

private:
    constexpr response_body_chunk(kind_type kind, std::string_view bytes, const shared_bytes* shared = nullptr) noexcept :
        bytes_(bytes),
        shared_(shared),
        kind_(kind) {}

    std::string_view bytes_;
    const shared_bytes* shared_;
    kind_type kind_;
};

class response_file_source final {
public:
    // `response` is borrowed until the last chunk was consumed.
    response_file_source(const http_response& response, response_file_io io);

    response_file_source(const response_file_source&) = delete;
    response_file_source& operator=(const response_file_source&) = delete;
    response_file_source(response_file_source&&) = delete;
    response_file_source& operator=(response_file_source&&) = delete;

    // Validates the first file range without reading any payload bytes, so a
    // transport can commit its head before acquiring flow-control credit.
    // Starts once; an unsettled result must be awaited before using the source.
    [[nodiscard]] std::variant<bool, task<bool>> open_first();

    // Yields the body in order: in-memory segments as borrowed views, file
    // ranges as read-ahead buffers of at most `max_bytes` (nonzero). `failed`
    // means a file could not be opened or read, ended early, changed
    // identity, or the read did not complete; failure() says why. Once the
    // head is committed the connection (HTTP/1) or stream (HTTP/2) must end.
    [[nodiscard]] task<response_body_chunk> next(std::size_t max_bytes = response_file_read_ahead_bytes, operation_deadline deadline = {});

    // After all payload bytes have been produced, validate trailing empty
    // file slices without invalidating the last chunk's borrowed storage.
    [[nodiscard]] task<bool> validate_empty_tail();

#if defined(__linux__)
    // A joined native send borrows the selected handle. Only successful
    // bytes advance the same cursor used by next() on fallback.
    struct native_range final {
        int input_;
        std::uint64_t offset_;
        std::size_t length_;
        http_response_file_identity identity_{http_response_file_identity::unchecked()};
        std::uint64_t size_{};
    };
    [[nodiscard]] std::optional<native_range> pending_native_range(std::size_t max_bytes) const noexcept;
    void consume_native(std::size_t bytes) noexcept;
    [[nodiscard]] const response_file_io& io() const& noexcept RUVIA_LIFETIMEBOUND {
        return io_;
    }
    const response_file_io& io() const&& = delete;
#endif

    // After a data chunk, consume just the immediately following memory
    // segment for a gather write without invalidating the current buffer.
    [[nodiscard]] std::string_view take_next_memory() noexcept;

    // Returns the read buffer once the last chunk's bytes were consumed, so a
    // body waiting for flow-control credit holds none; the next file chunk
    // allocates again.
    void release_buffer() noexcept;

    // A zero-length slice needs a read slot for validation but no DATA credit.
    [[nodiscard]] bool file_io_pending() const noexcept;

    // Whether the next chunk next() yields will be read from a file, so a
    // flow-controlled transport can wait for credit before reading it.
    [[nodiscard]] bool file_bytes_pending() const noexcept;

    [[nodiscard]] const response_file_failure* failure() const& noexcept RUVIA_LIFETIMEBOUND {
        return failure_ ? &*failure_ : nullptr;
    }
    const response_file_failure* failure() const&& = delete;

private:
    // Travels with either the pool job or the native request until completion.
    class read_buffer final {
    public:
        read_buffer() noexcept = default;

        [[nodiscard]] char* prepare(std::size_t bytes) & RUVIA_LIFETIMEBOUND;
        [[nodiscard]] const char* data() const& noexcept RUVIA_LIFETIMEBOUND {
            return buffer_.get();
        }
        const char* data() const&& = delete;
        void reset() noexcept;

    private:
        std::unique_ptr<char[]> buffer_;
        std::size_t capacity_{0};
    };

    struct read_state final {
        http_native_path_string path_;
        std::uint64_t size_{};
        http_response_file_identity identity_{http_response_file_identity::unchecked()};
        // A duplicate of the response's handle, or empty until the pool opens
        // path_ for a body framed without one.
        native_file_descriptor input_;
#if defined(_WIN32)
        // Reopened by handle on the pool, then transferred to the worker's IOCP.
        native_file_descriptor overlapped_;
#endif
        read_buffer buffer_;
        std::uint64_t position_{};
        std::size_t filled_{};
        std::error_code error_{};
        // input_ matched identity_ and size_ when it was first used.
        bool validated_{false};
#if defined(__linux__)
        bool cached_read_supported_{true};
#endif
    };

    struct native_reader;

    static void read_ahead(read_state& state, std::size_t bytes, bool completes_range);
    [[nodiscard]] std::variant<bool, task<bool>> fill(std::size_t bytes, bool completes_range, operation_deadline deadline = {});
    [[nodiscard]] task<bool> fill_native(std::size_t bytes, bool completes_range, operation_deadline deadline);
    [[nodiscard]] task<bool> fill_offloaded(std::size_t bytes, bool completes_range, operation_deadline deadline);
    [[nodiscard]] bool settle_read();
    void select_file(http_response_file_view file);

    const http_response& response_;
    response_file_io io_;
    read_state state_;
    std::shared_ptr<native_reader> reader_;
    std::optional<response_file_failure> failure_;
    const http_native_path_char* current_path_{};
    const http_response_file_descriptor* current_opened_{};
    std::uint64_t range_remaining_{};
    std::size_t next_segment_{};
    std::size_t segment_count_{};
    bool first_file_opened_{false};
    bool native_disabled_{false};
};

}  // namespace ruvia::detail
