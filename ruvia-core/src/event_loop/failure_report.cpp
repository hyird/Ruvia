#include "ruvia/failure_report.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <exception>
#include <limits>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <typeinfo>
#include <utility>

#include <asio/error.hpp>

#ifdef _WIN32
#include <charconv>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <asio/error_code.hpp>
#endif

#include "event_loop/failure_description.h"
#include "ruvia/blocking_pool.h"

namespace ruvia {

namespace {

[[nodiscard]] std::string_view exception_what_view(const std::exception& error) noexcept {
    const char* const text = error.what();
    return text != nullptr ? std::string_view(text) : std::string_view{};
}

#ifdef _WIN32
// Asio reports socket and resolver errors in its own system category, whose
// message() formats Win32 codes in the ANSI code page like std::system_category().
[[nodiscard]] bool is_windows_system_category(const std::error_category& category) noexcept {
    return category == std::system_category() || category == asio::system_category();
}

[[nodiscard]] bool is_message_trailing_space(wchar_t value) noexcept {
    return value == L' ' || value == L'\t' || value == L'\r' || value == L'\n';
}

// The Win32 system message for `value` in UTF-8, or empty when there is none.
[[nodiscard]] std::string windows_system_message(int value) {
    std::array<wchar_t, 1024> buffer;
    // MAX_WIDTH_MASK folds the message's line breaks into spaces.
    auto length = ::FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS | FORMAT_MESSAGE_MAX_WIDTH_MASK, nullptr, static_cast<DWORD>(value), 0, buffer.data(), static_cast<DWORD>(buffer.size()), nullptr);
    while (length > 0 && is_message_trailing_space(buffer[length - 1])) {
        --length;
    }
    if (length == 0) {
        return {};
    }
    const auto wide_length = static_cast<int>(length);
    const auto size = ::WideCharToMultiByte(CP_UTF8, 0, buffer.data(), wide_length, nullptr, 0, nullptr, nullptr);
    if (size <= 0) {
        return {};
    }
    std::string text(static_cast<std::size_t>(size), '\0');
    if (::WideCharToMultiByte(CP_UTF8, 0, buffer.data(), wide_length, text.data(), size, nullptr, nullptr) != size) {
        return {};
    }
    return text;
}

[[nodiscard]] std::string windows_error_code_text(const std::error_code& error) {
    auto text = windows_system_message(error.value());
    if (text.empty()) {
        std::array<char, std::numeric_limits<int>::digits10 + 3> digits;
        const auto end = std::to_chars(digits.data(), digits.data() + digits.size(), error.value()).ptr;
        text.assign(error.category().name()).append(":").append(digits.data(), end);
    }
    return text;
}

[[nodiscard]] std::string windows_system_error_text(const std::system_error& error, std::string_view what) {
    const auto native = error.code().message();
    auto text = windows_error_code_text(error.code());
    if (!what.ends_with(native)) {
        return text;
    }
    std::string result(what.substr(0, what.size() - native.size()));
    result.append(text);
    return result;
}
#endif

// Reporting is loudest exactly when the process is least able to afford it: an
// allocation failure or a dead upstream fails every connection at once, and
// stderr is a synchronous write that can block the reporting thread when it is
// redirected to a slow or full file. A flood would then slow the very recovery
// it is describing, and bury the first failure -- the informative one -- under
// thousands of identical consequences.
//
// So the reporter emits at most burst lines per window and counts the rest.
// The count is not lost: the next line that gets through carries it.
constexpr std::size_t burst = 20;
constexpr auto window = std::chrono::seconds(1);

std::atomic<unhandled_failure_sink> g_unhandled_failure_sink{nullptr};

using occurrence_suffix_buffer = std::array<char, 32>;

[[nodiscard]] std::string_view format_occurrence_suffix(occurrence_suffix_buffer& buffer, std::size_t occurrences) noexcept {
    if (occurrences <= 1) {
        return {};
    }
    const int length = std::snprintf(buffer.data(), buffer.size(), " (x%zu)", occurrences);
    if (length <= 0 || static_cast<std::size_t>(length) >= buffer.size()) {
        return {};
    }
    return {buffer.data(), static_cast<std::size_t>(length)};
}

void invoke_sink(unhandled_failure_sink sink, std::string_view context_value, std::string_view detail, std::size_t occurrences) noexcept {
    occurrence_suffix_buffer suffix_buffer;
    const auto suffix = format_occurrence_suffix(suffix_buffer, occurrences);
    if (!suffix.empty()) {
        // Short diagnostics need no heap allocation even during memory pressure.
        std::array<char, 256> local;
        if (detail.size() <= local.size() - suffix.size()) {
            if (!detail.empty()) {
                std::memcpy(local.data(), detail.data(), detail.size());
            }
            std::memcpy(local.data() + detail.size(), suffix.data(), suffix.size());
            sink(context_value, {local.data(), detail.size() + suffix.size()});
            return;
        }
        try {
            std::string combined;
            combined.reserve(detail.size() + suffix.size());
            combined.append(detail).append(suffix);
            sink(context_value, combined);
            return;
        } catch (...) {
            // Allocation failed; still deliver the unannotated detail.
        }
    }
    sink(context_value, detail);
}

// Both direct reporting and worker aggregation must consume what() inside
// the catch. The virtual call can reenter the runtime; read it only once.
template <typename deliver_type>
void describe_failure(const std::exception_ptr& exception, deliver_type deliver) {
    try {
        std::rethrow_exception(exception);
#ifdef _WIN32
    } catch (const std::system_error& error) {
        const auto what = exception_what_view(error);
        std::optional<std::string> utf8;
        if (is_windows_system_category(error.code().category())) {
            try {
                utf8.emplace(windows_system_error_text(error, what));
            } catch (...) {
                // Keep the original diagnostic if conversion cannot allocate.
            }
        }
        deliver(&error, what, utf8 ? &*utf8 : nullptr);
#endif
    } catch (const std::exception& error) {
        deliver(&error, exception_what_view(error), nullptr);
    } catch (...) {
        deliver(nullptr, "unknown exception", nullptr);
    }
}

struct rate_state final {
    std::mutex mutex_;
    std::chrono::steady_clock::time_point window_start_{};
    std::size_t emitted_{0};
    std::size_t suppressed_{0};
    bool started_{false};
};

rate_state& get_rate_state() noexcept {
    static rate_state state;
    return state;
}

// Decides whether this failure gets a line. Returns the number of failures
// suppressed since the last emitted line, to be reported alongside it.
struct rate_decision final {
    bool emit_{false};
    std::size_t suppressed_{0};
};

[[nodiscard]] rate_decision admit(std::size_t occurrences) noexcept {
    const auto now = std::chrono::steady_clock::now();
    auto& state_value = get_rate_state();
    const std::lock_guard guard(state_value.mutex_);

    if (!state_value.started_ || now - state_value.window_start_ >= window) {
        state_value.started_ = true;
        state_value.window_start_ = now;
        state_value.emitted_ = 0;
    }
    if (state_value.emitted_ >= burst) {
        constexpr auto max_count = (std::numeric_limits<std::size_t>::max)();
        state_value.suppressed_ = occurrences > max_count - state_value.suppressed_ ? max_count : state_value.suppressed_ + occurrences;
        return {};
    }
    ++state_value.emitted_;
    return {.emit_ = true, .suppressed_ = std::exchange(state_value.suppressed_, 0)};
}

// Holds the stdio lock of stderr, so the pieces of one line reach it together,
// without interleaving with any concurrent stdio writer.
class stream_lock final {
public:
    stream_lock() noexcept {
#if defined(_WIN32)
        _lock_file(stderr);
#else
        flockfile(stderr);
#endif
    }

    ~stream_lock() {
#if defined(_WIN32)
        _unlock_file(stderr);
#else
        funlockfile(stderr);
#endif
    }

    stream_lock(const stream_lock&) = delete;
    stream_lock& operator=(const stream_lock&) = delete;
};

void write_text(std::string_view text) noexcept {
    if (!text.empty()) {
        std::fwrite(text.data(), 1, text.size(), stderr);
    }
}

void write_diagnostic_field(std::string_view text) noexcept {
    constexpr std::string_view hex = "0123456789abcdef";
    std::size_t start = 0;
    for (std::size_t index = 0; index < text.size(); ++index) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte >= 0x20 && byte != 0x7f) {
            continue;
        }
        if (start < index) {
            write_text(text.substr(start, index - start));
        }
        const std::array<char, 4> escaped{'\\', 'x', hex[byte >> 4], hex[byte & 0x0f]};
        write_text({escaped.data(), escaped.size()});
        start = index + 1;
    }
    if (start < text.size()) {
        write_text(text.substr(start));
    }
}

void write_line(std::string_view context_value, std::string_view what, std::size_t occurrences, std::size_t suppressed) noexcept {
    occurrence_suffix_buffer occurrences_buffer;
    const auto occurrences_text = format_occurrence_suffix(occurrences_buffer, occurrences);
    std::array<char, 48> suppressed_text{};
    if (suppressed != 0) {
        std::snprintf(suppressed_text.data(), suppressed_text.size(), " (+%zu suppressed)", suppressed);
    }
    // Views are written by their exact length: they need not be NUL-terminated
    // and may be longer than printf's int precision can express.
    const stream_lock lock;
    write_text("ruvia: ");
    write_diagnostic_field(context_value);
    write_text(" failed: ");
    write_diagnostic_field(what);
    write_text(occurrences_text);
    write_text(suppressed_text.data());
    write_text("\n");
}

void report_unhandled_failure_message(std::string_view context_value, std::string_view detail, std::size_t occurrences) noexcept {
    if (const auto sink = g_unhandled_failure_sink.load(std::memory_order_acquire); sink != nullptr) {
        invoke_sink(sink, context_value, detail, occurrences);
        return;
    }
    const auto decision = admit(occurrences);
    if (!decision.emit_) {
        return;
    }
    write_line(context_value, detail, occurrences, decision.suppressed_);
}

}  // namespace

std::string error_code_text(const std::error_code& error) {
#ifdef _WIN32
    if (is_windows_system_category(error.category())) {
        return windows_error_code_text(error);
    }
#endif
    return error.message();
}

std::string system_error_text(const std::system_error& error) {
#ifdef _WIN32
    if (is_windows_system_category(error.code().category())) {
        return windows_system_error_text(error, exception_what_view(error));
    }
#endif
    return error.what();
}
unhandled_failure_sink set_unhandled_failure_sink(unhandled_failure_sink sink) noexcept {
    return g_unhandled_failure_sink.exchange(sink, std::memory_order_acq_rel);
}

unhandled_failure_sink get_unhandled_failure_sink() noexcept {
    return g_unhandled_failure_sink.load(std::memory_order_acquire);
}

namespace detail {

std::optional<failure_description> classify_failure(const std::exception_ptr& failure) {
    std::optional<failure_description> result;
    describe_failure(failure, [&](const std::exception* error, std::string_view what, [[maybe_unused]] std::string* utf8) {
        if (error == nullptr) {
            return;
        }
        result.emplace(failure_description{.type_ = typeid(*error), .what_ = std::string(what)});
#ifdef _WIN32
        if (utf8 != nullptr) {
            result->utf8_.emplace(std::move(*utf8));
        }
#endif
    });
    return result;
}

void report_unhandled_failure_detail(std::string_view context_value, std::string_view detail, std::size_t occurrences) noexcept {
    if (occurrences == 0) {
        return;
    }
    report_unhandled_failure_message(context_value, detail, occurrences);
}
}  // namespace detail

void report_unhandled_failure(std::string_view context_value, std::exception_ptr exception, std::size_t occurrences) noexcept {
    if (exception == nullptr || occurrences == 0) {
        return;
    }
    describe_failure(exception, [&](const std::exception*, std::string_view what, const std::string* utf8) noexcept {
        report_unhandled_failure_message(context_value, utf8 != nullptr ? std::string_view(*utf8) : what, occurrences);
    });
}

bool equivalent_failures(const std::exception_ptr& left, const std::exception_ptr& right) noexcept {
    if (left == right) {
        return true;
    }
    if (left == nullptr || right == nullptr) {
        return false;
    }
    // A caught exception may be a copy that dies with its catch block (MSVC's
    // rethrow_exception copies), so both messages are compared while both
    // handlers are still active; a what() pointer never leaves its catch.
    bool equivalent = false;
    try {
        std::rethrow_exception(left);
    } catch (const std::exception& left_error) {
        try {
            std::rethrow_exception(right);
        } catch (const std::exception& right_error) {
            equivalent = typeid(left_error) == typeid(right_error) && exception_what_view(left_error) == exception_what_view(right_error);
        } catch (...) {
        }
    } catch (...) {
    }
    return equivalent;
}

bool is_peer_disconnect_error(const std::error_code& error) noexcept {
    if (!error) {
        return false;
    }
    if (error == asio::error::eof || error == asio::error::connection_reset || error == asio::error::broken_pipe || error == asio::error::connection_aborted || error == asio::error::shut_down || error == asio::error::not_connected) {
        return true;
    }
    if (error == std::errc::broken_pipe || error == std::errc::connection_reset || error == std::errc::connection_aborted || error == std::errc::not_connected) {
        return true;
    }
    return false;
}

bool is_cancellation_error(const std::error_code& error) noexcept {
    if (!error) {
        return false;
    }
    return error == std::errc::operation_canceled || error == asio::error::operation_aborted;
}

bool is_peer_disconnect_or_cancellation(const std::error_code& error) noexcept {
    return is_peer_disconnect_error(error) || is_cancellation_error(error);
}

bool is_peer_disconnect_or_cancellation(const std::exception_ptr& exception) noexcept {
    if (exception == nullptr) {
        return false;
    }
    try {
        std::rethrow_exception(exception);
    } catch (const std::system_error& error) {
        return is_peer_disconnect_or_cancellation(error.code());
    } catch (const blocking_operation_rejected& rejected) {
        return rejected.status() == blocking_status::cancelled || rejected.status() == blocking_status::worker_stopping || rejected.status() == blocking_status::pool_stopped;
    } catch (...) {
        return false;
    }
}

}  // namespace ruvia
