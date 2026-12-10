#pragma once

#include <concepts>
#include <cstdint>
#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>
#include <variant>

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
    using rejected_storage_type = std::conditional_t<std::is_void_v<t_type>, std::monostate, t_type>;
    using accepted_storage_type = std::conditional_t<std::is_void_v<accepted_type>, std::monostate, accepted_type>;
    // Index 0: empty / consumed; index 1: rejected payload (non-void t_type); index 2: accepted value (non-void accepted_type).
    using storage_type = std::conditional_t<
        std::is_void_v<accepted_type>,
        std::conditional_t<std::is_void_v<t_type>, std::variant<std::monostate>, std::variant<std::monostate, t_type>>,
        std::variant<std::monostate, rejected_storage_type, accepted_type>>;

public:
    delivery_result(const delivery_result&) = delete;
    delivery_result& operator=(const delivery_result&) = delete;
    delivery_result(delivery_result&& other) noexcept(std::is_nothrow_move_constructible_v<storage_type>) :
        status_(other.status_),
        storage_(std::move(other.storage_)) {
        other.storage_.template emplace<0>();
    }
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

    template <typename self_type = accepted_type>
        requires(std::same_as<self_type, accepted_type> && !std::is_void_v<self_type>)
    [[nodiscard]] bool has_value() const noexcept {
        return status_ == accepted_status && storage_.index() == 2;
    }

    template <typename self_type = accepted_type>
        requires(std::same_as<self_type, accepted_type> && !std::is_void_v<self_type>)
    [[nodiscard]] const self_type& value() const& RUVIA_LIFETIMEBOUND {
        return require_accepted();
    }
    template <typename self_type = accepted_type>
        requires(std::same_as<self_type, accepted_type> && !std::is_void_v<self_type>)
    const self_type& value() const&& = delete;

    template <typename self_type = accepted_type>
        requires(std::same_as<self_type, accepted_type> && !std::is_void_v<self_type>)
    [[nodiscard]] self_type take_value() && {
        auto& accepted_value = require_accepted();
        const consume_on_return<accepted_storage_type> consumed{storage_};
        return std::move(accepted_value);
    }

    [[nodiscard]] const rejected_storage_type* rejected() const& noexcept RUVIA_LIFETIMEBOUND
        requires(!std::is_void_v<t_type>)
    {
        return status_ == accepted_status ? nullptr : std::get_if<1>(&storage_);
    }

    const rejected_storage_type* rejected() const&&
        requires(!std::is_void_v<t_type>)
    = delete;

    // A failed extraction retains the payload, in the state its move left it.
    // Only successful return-value construction consumes the rejected value.
    [[nodiscard]] rejected_storage_type take_rejected() &&
        requires(!std::is_void_v<t_type>)
    {
        auto* const rejected_value = std::get_if<1>(&storage_);
        if (status_ == accepted_status || rejected_value == nullptr) {
            throw std::logic_error("delivery result has no rejected value");
        }
        const consume_on_return<rejected_storage_type> consumed{storage_};
        return std::move(*rejected_value);
    }

    [[nodiscard]] friend bool operator==(const delivery_result& outcome, status_type status) noexcept {
        return outcome.status_ == status;
    }
    [[nodiscard]] friend bool operator==(status_type status, const delivery_result& outcome) noexcept {
        return outcome == status;
    }

private:
    friend struct detail::delivery_access;

    explicit delivery_result(status_type status) noexcept :
        status_(status),
        storage_(std::in_place_index<0>) {}

    delivery_result(status_type status, std::in_place_t, accepted_storage_type&& accepted_value) noexcept(std::is_nothrow_move_constructible_v<accepted_storage_type>)
        requires(!std::is_void_v<accepted_type>)
        :
        status_(status),
        storage_(std::in_place_index<2>, std::move(accepted_value)) {}

    template <typename rejected_value_type>
        requires(!std::is_void_v<t_type> && std::constructible_from<rejected_storage_type, rejected_value_type&&>)
    delivery_result(status_type status, rejected_value_type&& rejected) noexcept(std::is_nothrow_constructible_v<rejected_storage_type, rejected_value_type&&>) :
        status_(status),
        storage_(std::in_place_index<1>, std::forward<rejected_value_type>(rejected)) {}

    [[nodiscard]] const accepted_storage_type& require_accepted() const {
        if constexpr (!std::is_void_v<accepted_type>) {
            if (status_ == accepted_status) {
                if (const auto* const value_ptr = std::get_if<2>(&storage_)) {
                    return *value_ptr;
                }
            }
        }
        throw std::logic_error("delivery result has no accepted value");
    }

    [[nodiscard]] accepted_storage_type& require_accepted() {
        return const_cast<accepted_storage_type&>(std::as_const(*this).require_accepted());
    }

    // Empties the storage once the return value is constructed; a throwing
    // move leaves the payload in place, in the state its move left it.
    template <typename moved_type>
    struct consume_on_return final {
        explicit consume_on_return(storage_type& storage) noexcept :
            storage_(storage) {}
        consume_on_return(const consume_on_return&) = delete;
        consume_on_return& operator=(const consume_on_return&) = delete;
        ~consume_on_return() {
            if constexpr (std::is_nothrow_move_constructible_v<moved_type>) {
                storage_.template emplace<0>();
            } else if (std::uncaught_exceptions() == exceptions_) {
                storage_.template emplace<0>();
            }
        }
        storage_type& storage_;
        const int exceptions_{std::is_nothrow_move_constructible_v<moved_type> ? 0 : std::uncaught_exceptions()};
    };

    status_type status_;
    storage_type storage_;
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
private:
    template <typename result_type>
    struct accepted_status_traits;

    template <typename t_type, typename status_type, status_type accepted_status, typename accepted_type>
    struct accepted_status_traits<delivery_result<t_type, status_type, accepted_status, accepted_type>> final {
        static constexpr status_type value = accepted_status;
        using payload_value_type = t_type;
        using accepted_value_type = accepted_type;
    };

    template <typename result_type>
    [[nodiscard]] static constexpr auto accepted_status_of() noexcept {
        return accepted_status_traits<result_type>::value;
    }

public:
    template <typename result_type>
    [[nodiscard]] static result_type accept() noexcept {
        return result_type(accepted_status_of<result_type>());
    }

    template <typename result_type, typename accepted_value_type>
    [[nodiscard]] static result_type accept(accepted_value_type&& accepted_value) noexcept(std::is_nothrow_constructible_v<typename accepted_status_traits<result_type>::accepted_value_type, accepted_value_type&&>) {
        return result_type(accepted_status_of<result_type>(), std::in_place, std::forward<accepted_value_type>(accepted_value));
    }

    template <typename result_type, typename status_type>
        requires std::is_void_v<typename accepted_status_traits<result_type>::payload_value_type>
    [[nodiscard]] static result_type reject(status_type status) {
        if (status == accepted_status_of<result_type>()) {
            throw std::invalid_argument("rejected delivery result requires a rejection status");
        }
        return result_type(status);
    }

    template <typename result_type, typename status_type, typename rejected_type>
    [[nodiscard]] static result_type reject(status_type status, rejected_type&& value) {
        if (status == accepted_status_of<result_type>()) {
            throw std::invalid_argument("rejected delivery result requires a rejection status");
        }
        return result_type(status, std::forward<rejected_type>(value));
    }
};

}  // namespace detail

}  // namespace ruvia
