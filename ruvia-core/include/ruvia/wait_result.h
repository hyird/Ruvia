#pragma once

#include <concepts>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"

namespace ruvia::detail {
template <typename t_type>
class wait_value final {
public:
    template <typename u_type>
        requires(!std::same_as<std::remove_cvref_t<u_type>, wait_value>) && std::constructible_from<t_type, u_type&&>
    explicit wait_value(u_type&& value) noexcept(std::is_nothrow_constructible_v<t_type, u_type&&>) :
        value_(std::forward<u_type>(value)) {}

    t_type value_;
};

template <>
class wait_value<void> final {
public:
    constexpr wait_value() noexcept = default;
};
}  // namespace ruvia::detail

namespace ruvia {

enum class wait_status : std::uint8_t {
    value,
    closed,
    // The bound worker is shutting down: its stopping notification arrived, or
    // a timed wait found (or was pending when) the worker's timer queue stopped.
    worker_stopping,
    timed_out,
    cancelled,
};

// Worker-bound waits have five mutually exclusive outcomes. A status is always
// available for exhaustive handling; only value owns a payload (or marks unit
// completion when T = void).
template <typename t_type>
class wait_result final {
public:
    wait_result(const wait_result&) = default;
    wait_result(wait_result&& other) noexcept(std::is_void_v<t_type> || std::is_nothrow_move_constructible_v<t_type>) :
        status_(other.status_),
        consumed_(std::exchange(other.consumed_, true)),
        value_(std::move(other.value_)) {
        other.value_.reset();
    }
    wait_result& operator=(const wait_result&) = delete;
    wait_result& operator=(wait_result&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return !consumed_;
    }

    [[nodiscard]] wait_status status() const noexcept {
        return status_;
    }

    [[nodiscard]] bool has_value() const noexcept {
        return !consumed_ && status_ == wait_status::value && value_.has_value();
    }

    [[nodiscard]] bool ok() const noexcept {
        return has_value();
    }

    [[nodiscard]] std::add_lvalue_reference_t<const t_type> value() const& RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<t_type>)
    {
        if (!has_value()) {
            throw std::logic_error("worker wait result has no value");
        }
        return value_->value_;
    }

    void value() const&
        requires std::is_void_v<t_type>
    {
        if (!has_value()) {
            throw std::logic_error("worker wait result has no value");
        }
    }

    std::add_lvalue_reference_t<const t_type> value() const&&
        requires(!std::is_void_v<t_type>)
    = delete;
    void value() const&&
        requires std::is_void_v<t_type>
    = delete;

    [[nodiscard]] t_type take_value() &&
        requires(!std::is_void_v<t_type>)
    {
        if (!has_value()) {
            throw std::logic_error("worker wait result has no value");
        }
        t_type extracted(std::move(value_->value_));
        value_.reset();
        consumed_ = true;
        return extracted;
    }

    void take_value() &&
        requires std::is_void_v<t_type>
    {
        if (!has_value()) {
            throw std::logic_error("worker wait result has no value");
        }
        value_.reset();
        consumed_ = true;
    }

    template <typename u_type>
        requires(!std::is_void_v<t_type> && std::constructible_from<t_type, u_type&&>)
    [[nodiscard]] static wait_result from_value(u_type&& value) noexcept(std::is_nothrow_constructible_v<t_type, u_type&&>) {
        return wait_result(std::in_place, std::forward<u_type>(value));
    }

    [[nodiscard]] static wait_result from_value() noexcept
        requires std::is_void_v<t_type>
    {
        return wait_result(std::in_place);
    }

    [[nodiscard]] static wait_result from_status(wait_status status) {
        switch (status) {
            case wait_status::closed:
            case wait_status::worker_stopping:
            case wait_status::timed_out:
            case wait_status::cancelled:
                return wait_result(status);
            case wait_status::value:
                break;
        }
        throw std::invalid_argument("worker wait status result requires a non-value status");
    }

private:
    template <typename... args_type>
    explicit wait_result(std::in_place_t, args_type&&... args) noexcept(std::is_nothrow_constructible_v<detail::wait_value<t_type>, args_type&&...>) :
        status_(wait_status::value),
        value_(std::in_place, std::forward<args_type>(args)...) {}

    explicit wait_result(wait_status status) noexcept :
        status_(status) {}

    wait_status status_;
    bool consumed_{false};
    std::optional<detail::wait_value<t_type>> value_;
};

}  // namespace ruvia
