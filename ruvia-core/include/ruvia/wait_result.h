#pragma once

#include <concepts>
#include <cstdint>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/detail/result_payload.h"
#include "ruvia/lifetimebound.h"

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

// Worker-bound waits have five mutually exclusive outcomes. Move-only.
// status() and ok() reflect the immutable outcome category; valid() and
// has_value() track whether the payload has not yet been consumed.
template <typename t_type>
class wait_result final {
public:
    wait_result(const wait_result&) = delete;
    wait_result& operator=(const wait_result&) = delete;
    wait_result(wait_result&&) = default;
    wait_result& operator=(wait_result&&) = delete;

    [[nodiscard]] bool valid() const noexcept {
        return payload_.valid();
    }

    [[nodiscard]] wait_status status() const noexcept {
        return status_;
    }

    [[nodiscard]] bool ok() const noexcept {
        return status_ == wait_status::value;
    }

    [[nodiscard]] bool has_value() const noexcept {
        return payload_.get_if() != nullptr;
    }

    [[nodiscard]] std::add_lvalue_reference_t<const t_type> value() const& RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<t_type>)
    {
        return payload_.value();
    }

    void value() const&
        requires std::is_void_v<t_type>
    {
        (void)payload_.value();
    }

    std::add_lvalue_reference_t<const t_type> value() const&& = delete;

    [[nodiscard]] t_type take_value() &&
        requires(!std::is_void_v<t_type>)
    {
        return std::move(payload_).take();
    }

    void take_value() &&
        requires std::is_void_v<t_type>
    {
        (void)std::move(payload_).take();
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
    explicit wait_result(std::in_place_t, args_type&&... args) noexcept(std::is_void_v<t_type> || std::is_nothrow_constructible_v<t_type, args_type&&...>) :
        status_(wait_status::value),
        payload_(std::in_place_index<0>, std::forward<args_type>(args)...) {}

    explicit wait_result(wait_status status) noexcept :
        status_(status),
        payload_(std::in_place_index<1>) {}

    wait_status status_;
    detail::result_payload<t_type, void> payload_;
};

}  // namespace ruvia
