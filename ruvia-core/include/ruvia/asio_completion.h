#pragma once

#include <exception>
#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"

namespace ruvia {

// Asio completion signatures always provide an error code and may also provide
// a result that remains meaningful on partial failure (for example transferred
// bytes). Move-only; code()/ok()/failed() remain stable after moving or
// take_value(), while has_value() becomes false and subsequent value()/take_value()
// throw std::logic_error.
template <typename result_type>
class asio_completion final {
public:
    asio_completion(std::error_code code, result_type value) noexcept(std::is_nothrow_move_constructible_v<result_type>) :
        error_code_(code),
        result_(std::move(value)) {}

    asio_completion(const asio_completion&) = delete;
    asio_completion& operator=(const asio_completion&) = delete;
    asio_completion(asio_completion&& other) noexcept(std::is_nothrow_move_constructible_v<result_type>) :
        error_code_(other.error_code_),
        result_(std::move(other.result_)),
        consumed_(std::exchange(other.consumed_, true)) {}
    asio_completion& operator=(asio_completion&&) = delete;

    [[nodiscard]] std::error_code code() const noexcept {
        return error_code_;
    }

    [[nodiscard]] bool ok() const noexcept {
        return !error_code_;
    }

    [[nodiscard]] bool failed() const noexcept {
        return static_cast<bool>(error_code_);
    }

    [[nodiscard]] bool has_value() const noexcept {
        return !consumed_;
    }

    [[nodiscard]] const result_type& value() const& RUVIA_LIFETIMEBOUND {
        if (consumed_) {
            throw std::logic_error("asio_completion value has been moved from");
        }
        return result_;
    }
    const result_type& value() const&& = delete;

    [[nodiscard]] result_type take_value() && {
        if (consumed_) {
            throw std::logic_error("asio_completion value has been moved from");
        }
        struct consume_on_return final {
            explicit consume_on_return(bool& flag) noexcept :
                flag_(flag) {}
            consume_on_return(const consume_on_return&) = delete;
            consume_on_return& operator=(const consume_on_return&) = delete;
            ~consume_on_return() {
                if constexpr (std::is_nothrow_move_constructible_v<result_type>) {
                    flag_ = true;
                } else if (std::uncaught_exceptions() == exceptions_) {
                    flag_ = true;
                }
            }
            bool& flag_;
            const int exceptions_{std::is_nothrow_move_constructible_v<result_type> ? 0 : std::uncaught_exceptions()};
        } consumed{consumed_};
        return std::move(result_);
    }

private:
    std::error_code error_code_;
    result_type result_;
    bool consumed_{false};
};

template <>
class asio_completion<void> final {
public:
    explicit asio_completion(std::error_code code) noexcept :
        error_code_(code) {}

    asio_completion(const asio_completion&) = delete;
    asio_completion& operator=(const asio_completion&) = delete;
    asio_completion(asio_completion&& other) noexcept = default;
    asio_completion& operator=(asio_completion&&) = delete;

    [[nodiscard]] std::error_code code() const noexcept {
        return error_code_;
    }

    [[nodiscard]] bool ok() const noexcept {
        return !error_code_;
    }

    [[nodiscard]] bool failed() const noexcept {
        return static_cast<bool>(error_code_);
    }

private:
    std::error_code error_code_;
};

}  // namespace ruvia
