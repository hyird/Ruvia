#pragma once

#include <concepts>
#include <system_error>
#include <type_traits>
#include <utility>
#include <variant>

#include "ruvia/detail/result_payload.h"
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
public:
    explicit asio_completion(std::error_code code) noexcept
        requires std::is_void_v<result_type>
        :
        error_code_(code) {}

    template <typename value_type = result_type>
        requires(!std::is_void_v<result_type> && std::constructible_from<result_type, value_type&&>)
    asio_completion(std::error_code code, value_type&& value) noexcept(std::is_nothrow_constructible_v<result_type, value_type&&>) :
        error_code_(code),
        payload_(std::in_place_index<0>, std::forward<value_type>(value)) {}

    asio_completion(const asio_completion&) = default;
    asio_completion(asio_completion&&) = default;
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
        return payload_.valid();
    }

    [[nodiscard]] std::add_lvalue_reference_t<const result_type> value() const& RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<result_type>)
    {
        return payload_.value();
    }
    std::add_lvalue_reference_t<const result_type> value() const&& = delete;

    [[nodiscard]] result_type take_value() &&
        requires(!std::is_void_v<result_type>)
    {
        return std::move(payload_).take();
    }

private:
    std::error_code error_code_;
    [[no_unique_address]] std::conditional_t<std::is_void_v<result_type>, std::monostate, detail::result_payload<result_type>> payload_;
};

}  // namespace ruvia
