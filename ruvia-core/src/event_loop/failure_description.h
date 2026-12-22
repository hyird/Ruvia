#pragma once

#include <exception>
#include <optional>
#include <string>
#include <string_view>
#include <typeindex>

namespace ruvia::detail {

// what() may belong to a temporary copy made by rethrow_exception. Only the
// original bytes participate in equality, even when Windows needs UTF-8 output.
struct failure_description final {
    std::type_index type_;
    std::string what_;
#ifdef _WIN32
    std::optional<std::string> utf8_{};
#endif

    [[nodiscard]] std::string_view text() const& noexcept {
#ifdef _WIN32
        if (utf8_) {
            return *utf8_;
        }
#endif
        return what_;
    }
    std::string_view text() const&& = delete;

    [[nodiscard]] friend bool operator==(const failure_description& left, const failure_description& right) noexcept {
        return left.type_ == right.type_ && left.what_ == right.what_;
    }
};

// A non-standard exception is comparable only by exception_ptr identity.
[[nodiscard]] std::optional<failure_description> classify_failure(const std::exception_ptr& failure);

}  // namespace ruvia::detail
