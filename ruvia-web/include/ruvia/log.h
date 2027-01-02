#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/move_only_function.h"

namespace ruvia {

enum class log_level : std::uint8_t {
    trace = 0,
    debug = 1,
    info = 2,
    warn = 3,
    error = 4,
    off = 5,
};

[[nodiscard]] constexpr std::string_view log_level_name(log_level level) noexcept {
    switch (level) {
        case log_level::trace:
            return "TRACE";
        case log_level::debug:
            return "DEBUG";
        case log_level::info:
            return "INFO";
        case log_level::warn:
            return "WARN";
        case log_level::error:
            return "ERROR";
        case log_level::off:
            return "OFF";
    }
    return "UNKNOWN";
}

struct log_field final {
    std::string_view key_{};
    std::string_view value_{};
};

// Views borrow the caller's arguments for the duration of the sink callback.
struct log_record final {
    log_level level_{log_level::info};
    std::chrono::system_clock::time_point timestamp_{};
    std::string_view category_{};
    std::string_view message_{};
    std::span<const log_field> fields_{};
};

// Synchronous and reentrant. A sink shared by threads must synchronize its
// own mutable data. Allocation and sink failures propagate to the caller.
using log_sink = move_only_function<void(const log_record&) const>;

struct logger_options final {
    log_level min_level_{log_level::info};
    std::string category_{};
    // Empty sink writes formatted UTC ISO-8601 lines to stderr.
    log_sink sink_{};
};

// Lightweight, thread-safe value-handle structured logger without any global
// mutable state. Copies share the underlying sink and atomic level filter;
// with_category() creates a child logger sharing the same sink and filter.
class logger final {
public:
    explicit logger(logger_options options = {});

    [[nodiscard]] logger with_category(std::string category) const;

    void set_level(log_level level) noexcept;
    [[nodiscard]] log_level level() const noexcept;
    [[nodiscard]] bool enabled(log_level level) const noexcept;
    [[nodiscard]] std::string_view category() const& noexcept RUVIA_LIFETIMEBOUND {
        return category_ ? std::string_view(*category_) : std::string_view{};
    }
    std::string_view category() const&& = delete;

    void log(log_level level, std::string_view message, argument_list<log_field> fields = {}) const;
    void trace(std::string_view message, argument_list<log_field> fields = {}) const {
        log(log_level::trace, message, fields.span());
    }
    void debug(std::string_view message, argument_list<log_field> fields = {}) const {
        log(log_level::debug, message, fields.span());
    }
    void info(std::string_view message, argument_list<log_field> fields = {}) const {
        log(log_level::info, message, fields.span());
    }
    void warn(std::string_view message, argument_list<log_field> fields = {}) const {
        log(log_level::warn, message, fields.span());
    }
    void error(std::string_view message, argument_list<log_field> fields = {}) const {
        log(log_level::error, message, fields.span());
    }

private:
    struct shared_state;
    logger(std::shared_ptr<shared_state> state, std::string category);

    std::shared_ptr<shared_state> state_;
    std::shared_ptr<const std::string> category_;
};

}  // namespace ruvia
