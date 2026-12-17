#pragma once

#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"

namespace ruvia {

// Asio completion signatures always provide an error code and may also provide
// a result that remains meaningful on partial failure (for example transferred
// bytes). The completion therefore owns both fields. Void completions carry
// only the error code: the value accessors and the two-argument constructor
// exist only for a non-void result_type.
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
    asio_completion(asio_completion&&) noexcept(std::is_void_v<result_type> || std::is_nothrow_move_constructible_v<result_type>) = default;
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

    [[nodiscard]] const result_storage_type& value() const& noexcept RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<result_type>)
    {
        return result_;
    }
    const result_storage_type& value() const&& = delete;

    [[nodiscard]] result_storage_type take_value() && noexcept(std::is_nothrow_move_constructible_v<result_storage_type>)
        requires(!std::is_void_v<result_type>)
    {
        return std::move(result_);
    }

private:
    std::error_code error_code_;
    [[no_unique_address]] result_storage_type result_;
};

}  // namespace ruvia
