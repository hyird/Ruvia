#pragma once

#include <cstddef>
#include <string>
#include <string_view>

#include "ruvia/borrowed_text.h"
#include "ruvia/utf8.h"

namespace ruvia {

inline constexpr std::size_t max_validation_text_bytes = 1024;

struct validation_issue_options final {
    borrowed_text field_{};
    borrowed_text code_{};
    borrowed_text message_{};
};

class validation_issue final {
public:
    explicit validation_issue(validation_issue_options options) :
        field_(utf8_prefix(options.field_, max_validation_text_bytes)),
        code_(utf8_prefix(options.code_, max_validation_text_bytes)),
        message_(utf8_prefix(options.message_, max_validation_text_bytes)) {}

    validation_issue(const validation_issue&) = default;
    validation_issue(validation_issue&&) noexcept = default;

    validation_issue& operator=(const validation_issue& other) {
        if (this != &other) {
            validation_issue candidate(other);
            swap(candidate);
        }
        return *this;
    }

    validation_issue& operator=(validation_issue&& other) noexcept {
        if (this != &other) {
            swap(other);
            other.field_.clear();
            other.code_.clear();
            other.message_.clear();
        }
        return *this;
    }

    [[nodiscard]] std::string_view field() const& noexcept RUVIA_LIFETIMEBOUND {
        return field_;
    }
    std::string_view field() const&& = delete;

    [[nodiscard]] std::string_view code() const& noexcept RUVIA_LIFETIMEBOUND {
        return code_;
    }
    std::string_view code() const&& = delete;

    [[nodiscard]] std::string_view message() const& noexcept RUVIA_LIFETIMEBOUND {
        return message_;
    }
    std::string_view message() const&& = delete;

    [[nodiscard]] friend bool operator==(const validation_issue&, const validation_issue&) noexcept = default;

private:
    void swap(validation_issue& other) noexcept {
        field_.swap(other.field_);
        code_.swap(other.code_);
        message_.swap(other.message_);
    }

    std::string field_;
    std::string code_;
    std::string message_;
};

using borrowed_validation_issues = borrowed_span<validation_issue>;

}  // namespace ruvia
