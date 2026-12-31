#pragma once

#include <stdexcept>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"

namespace ruvia {

// Asio completion signatures always provide an error code and may also provide
// a result that remains meaningful on partial failure (for example transferred
// bytes). The completion therefore owns both fields. Void completions carry
// only the error code: the value accessors and the two-argument constructor
// exist only for a non-void result_type. Moving or take_value() consumes the
// payload so has_value() becomes false while code()/ok()/failed() stay noexcept.
template <typename result_type>
class asio_completion final {
    struct empty_result final {};
    using result_storage_type = std::conditional_t<std::is_void_v<result_type>, empty_result, result_type>;

public:
    explicit asio_completion(std::error_code code) noexcept
        requires std::is_void_v<result_type>
        :
        error_code_(code),
        result_{} {}

    asio_completion(std::error_code code, result_storage_type value) noexcept(std::is_nothrow_move_constructible_v<result_storage_type>)
        requires(!std::is_void_v<result_type>)
        :
        error_code_(code),
        result_(std::move(value)) {}

    asio_completion(const asio_completion&) = default;
    asio_completion(asio_completion&& other) noexcept(std::is_void_v<result_type> || std::is_nothrow_move_constructible_v<result_storage_type>) :
        error_code_(other.error_code_),
        result_(std::move(other.result_)),
        consumed_(std::exchange(other.consumed_, true)) {}
    asio_completion& operator=(const asio_completion&) = delete;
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

    [[nodiscard]] bool has_value() const noexcept
        requires(!std::is_void_v<result_type>)
    {
        return !consumed_;
    }

    [[nodiscard]] const result_storage_type& value() const& RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<result_type>)
    {
        if (consumed_) {
            throw std::logic_error("asio_completion value has been moved from");
        }
        return result_;
    }
    const result_storage_type& value() const&& = delete;

    [[nodiscard]] result_storage_type take_value() &&
        requires(!std::is_void_v<result_type>)
    {
        if (consumed_) {
            throw std::logic_error("asio_completion value has been moved from");
        }
        auto extracted = std::move(result_);
        consumed_ = true;
        return extracted;
    }

private:
    std::error_code error_code_;
    [[no_unique_address]] result_storage_type result_;
    bool consumed_{false};
};

}  // namespace ruvia
