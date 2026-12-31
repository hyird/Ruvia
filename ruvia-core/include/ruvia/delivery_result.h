#pragma once

#include <cstdint>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ruvia/detail/result_payload.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"

namespace ruvia::detail {
struct delivery_access;
}  // namespace ruvia::detail

namespace ruvia {

// The outcome of a bounded delivery: post, send, complete, or start.
// The category is fixed at construction. A rejection owns the unconsumed
// payload when t_type is not void; when accepted_type is not void, acceptance
// owns that value (the started operation). take_rejected(), take_value(), and
// move construction all consume the source payload and reset storage to the
// empty state, leaving rejected() == nullptr, has_value() == false, and making
// subsequent takes throw std::logic_error. Only the delivering primitive
// produces results, so an accepted result always reflects a real admission.
template <typename t_type, typename status_type, status_type accepted_status, typename accepted_type = void>
class delivery_result final {
public:
    delivery_result(const delivery_result&) = delete;
    delivery_result& operator=(const delivery_result&) = delete;
    delivery_result(delivery_result&&) = default;
    delivery_result& operator=(delivery_result&&) = delete;

    [[nodiscard]] status_type status() const noexcept {
        return status_;
    }

    [[nodiscard]] bool accepted() const noexcept {
        return status_ == accepted_status;
    }

    [[nodiscard]] bool ok() const noexcept {
        return accepted();
    }

    [[nodiscard]] bool has_value() const noexcept
        requires(!std::is_void_v<accepted_type>)
    {
        return payload_.get_if() != nullptr;
    }

    [[nodiscard]] std::add_lvalue_reference_t<const accepted_type> value() const& RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<accepted_type>)
    {
        return payload_.value();
    }
    std::add_lvalue_reference_t<const accepted_type> value() const&& = delete;

    [[nodiscard]] accepted_type take_value() &&
        requires(!std::is_void_v<accepted_type>)
    {
        return std::move(payload_).take();
    }

    [[nodiscard]] const t_type* rejected() const& noexcept RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<t_type>)
    {
        return payload_.template get_if<1>();
    }
    const t_type* rejected() const&& = delete;

    [[nodiscard]] t_type take_rejected() &&
        requires(!std::is_void_v<t_type>)
    {
        return std::move(payload_).template take<1>();
    }

    [[nodiscard]] friend bool operator==(const delivery_result& outcome, status_type status) noexcept {
        return outcome.status_ == status;
    }
    [[nodiscard]] friend bool operator==(status_type status, const delivery_result& outcome) noexcept {
        return outcome == status;
    }

private:
    friend struct detail::delivery_access;

    template <typename... args_type>
        requires(sizeof...(args_type) == (std::is_void_v<accepted_type> ? 0 : 1))
    explicit delivery_result(std::in_place_t, args_type&&... args) noexcept(std::is_void_v<accepted_type> || std::is_nothrow_constructible_v<accepted_type, args_type&&...>) :
        status_(accepted_status),
        payload_(std::in_place_index<0>, std::forward<args_type>(args)...) {}

    template <typename... args_type>
        requires(sizeof...(args_type) == (std::is_void_v<t_type> ? 0 : 1))
    explicit delivery_result(status_type status, args_type&&... args) :
        status_(status != accepted_status ? status : throw std::invalid_argument("rejected delivery result requires a rejection status")),
        payload_(std::in_place_index<1>, std::forward<args_type>(args)...) {}

    status_type status_;
    detail::result_payload<accepted_type, t_type> payload_;
};

// Admission of one callable into a worker queue or the blocking pool.
enum class post_status : std::uint8_t {
    accepted,
    queue_full,
    // The worker or pool no longer admits work.
    stopping,
};

template <typename signature_type = void()>
using post_result = delivery_result<move_only_function<signature_type>, post_status, post_status::accepted>;

namespace detail {

// The producer side of delivery_result, reserved to the delivering
// primitives so callers cannot fabricate an accepted outcome.
struct delivery_access final {
    template <typename result_type, typename... args_type>
    [[nodiscard]] static result_type accept(args_type&&... args) noexcept(noexcept(result_type(std::in_place, std::forward<args_type>(args)...))) {
        return result_type(std::in_place, std::forward<args_type>(args)...);
    }

    template <typename result_type, typename status_type, typename... args_type>
    [[nodiscard]] static result_type reject(status_type status, args_type&&... args) {
        return result_type(status, std::forward<args_type>(args)...);
    }
};

}  // namespace detail

}  // namespace ruvia
