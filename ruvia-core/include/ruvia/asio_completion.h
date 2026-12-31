#pragma once

#include <concepts>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/detail/result_payload.h"
#include "ruvia/lifetimebound.h"

namespace ruvia {

// Asio completion signatures always provide an error code and may also provide
// a result that remains meaningful on partial failure (for example transferred
// bytes). Move-only; code()/ok()/failed() remain stable after moving or
// take_value(), while has_value() becomes false and subsequent
// value()/take_value() throw std::logic_error.
template <typename result_type>
class asio_completion final {
public:
    template <typename value_type = result_type>
        requires std::constructible_from<result_type, value_type&&>
    asio_completion(std::error_code code, value_type&& value) noexcept(std::is_nothrow_constructible_v<result_type, value_type&&>) :
        error_code_(code),
        payload_(std::in_place_index<0>, std::forward<value_type>(value)) {}

    asio_completion(const asio_completion&) = delete;
    asio_completion& operator=(const asio_completion&) = delete;
    asio_completion(asio_completion&&) = default;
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
        return payload_.valid();
    }

    [[nodiscard]] const result_type& value() const& RUVIA_LIFETIMEBOUND {
        return payload_.value();
    }
    const result_type& value() const&& = delete;

    [[nodiscard]] result_type take_value() && {
        return std::move(payload_).take();
    }

private:
    std::error_code error_code_;
    detail::result_payload<result_type> payload_;
};

template <>
class asio_completion<void> final {
public:
    explicit asio_completion(std::error_code code) noexcept :
        error_code_(code) {}

    asio_completion(const asio_completion&) = delete;
    asio_completion& operator=(const asio_completion&) = delete;
    asio_completion(asio_completion&&) noexcept = default;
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
