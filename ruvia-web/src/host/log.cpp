#include "ruvia/log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <memory>
#include <string>
#include <string_view>
#include <utility>

#include "ruvia/model_scalars.h"

namespace ruvia {
namespace {

void append_sanitized(std::string& out, std::string_view text) {
    for (const char ch : text) {
        if (ch == '\r') {
            out.append("\\r");
        } else if (ch == '\n') {
            out.append("\\n");
        } else {
            out.push_back(ch);
        }
    }
}

void default_stderr_sink(const log_record& record) {
    std::string line;
    line.reserve(64 + record.category_.size() + record.message_.size() + record.fields_.size() * 24);
    detail::append_rfc3339(line, std::chrono::floor<std::chrono::milliseconds>(record.timestamp_));
    line.push_back(' ');
    line.append(log_level_name(record.level_));
    if (!record.category_.empty()) {
        line.append(" [");
        append_sanitized(line, record.category_);
        line.push_back(']');
    }
    line.push_back(' ');
    append_sanitized(line, record.message_);
    for (const auto& field : record.fields_) {
        if (field.key_.empty()) {
            continue;
        }
        line.push_back(' ');
        append_sanitized(line, field.key_);
        line.push_back('=');
        append_sanitized(line, field.value_);
    }
    line.push_back('\n');
    (void)std::fwrite(line.data(), 1, line.size(), stderr);
}

}  // namespace

struct logger::shared_state final {
    shared_state(log_level level, log_sink sink) noexcept :
        min_level_(level),
        sink_(std::move(sink)) {}

    std::atomic<log_level> min_level_;
    const log_sink sink_;
};

logger::logger(logger_options options) :
    logger(std::make_shared<shared_state>(options.min_level_, std::move(options.sink_)), std::move(options.category_)) {}

logger::logger(std::shared_ptr<shared_state> state, std::string category) :
    state_(std::move(state)),
    category_(category.empty() ? nullptr : std::make_shared<const std::string>(std::move(category))) {}

logger logger::with_category(std::string category) const {
    return logger(state_, std::move(category));
}

void logger::set_level(log_level level) noexcept {
    if (state_) {
        state_->min_level_.store(level, std::memory_order_release);
    }
}

log_level logger::level() const noexcept {
    return state_ ? state_->min_level_.load(std::memory_order_acquire) : log_level::off;
}

bool logger::enabled(log_level level) const noexcept {
    return level < log_level::off && level >= this->level();
}

void logger::log(log_level level, std::string_view message, argument_list<log_field> fields) const {
    if (!enabled(level)) {
        return;
    }
    const log_record record{
        .level_ = level,
        .timestamp_ = std::chrono::system_clock::now(),
        .category_ = category(),
        .message_ = message,
        .fields_ = fields.span(),
    };
    if (state_->sink_) {
        // A reentrant sink may replace the last handle while reading the record.
        const auto pinned = *this;
        pinned.state_->sink_(record);
    } else {
        default_stderr_sink(record);
    }
}

}  // namespace ruvia
