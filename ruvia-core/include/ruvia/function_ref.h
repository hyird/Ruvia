#pragma once

#include <bit>
#include <concepts>
#include <cstddef>
#include <exception>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

#include "ruvia/lifetimebound.h"
#include "ruvia/move_only_function.h"

namespace ruvia {

namespace detail {

template <typename value_type>
inline constexpr bool is_function_pointer_v = std::is_pointer_v<value_type> && std::is_function_v<std::remove_pointer_t<value_type>>;

template <typename signature_type>
concept valid_function_ref_signature =
    requires { typename function_signature<signature_type>::plain_type; };

template <typename other_signature, typename signature_type>
inline constexpr bool is_convertible_function_ref_signature_v = false;

template <typename other_signature, typename signature_type>
    requires valid_function_ref_signature<other_signature> && valid_function_ref_signature<signature_type>
inline constexpr bool is_convertible_function_ref_signature_v<other_signature, signature_type> =
    (!std::same_as<other_signature, signature_type>) &&
    std::same_as<typename function_signature<other_signature>::plain_type, typename function_signature<signature_type>::plain_type> &&
    (!function_signature<signature_type>::is_const || function_signature<other_signature>::is_const) &&
    (!function_signature<signature_type>::is_noexcept || function_signature<other_signature>::is_noexcept);

template <typename owner_signature, typename signature_type, bool const_owner>
inline constexpr bool is_function_ref_owner_signature_v = false;

template <typename owner_signature, typename signature_type, bool const_owner>
    requires valid_function_ref_signature<owner_signature> && valid_function_ref_signature<signature_type>
inline constexpr bool is_function_ref_owner_signature_v<owner_signature, signature_type, const_owner> =
    std::same_as<typename function_signature<owner_signature>::plain_type, typename function_signature<signature_type>::plain_type> &&
    (const_owner ? function_signature<owner_signature>::is_const : (!function_signature<owner_signature>::is_const && !function_signature<signature_type>::is_const)) &&
    (!function_signature<signature_type>::is_noexcept || function_signature<owner_signature>::is_noexcept);

template <typename signature_type, typename target_type, typename plain_signature = typename function_signature<signature_type>::plain_type>
inline constexpr bool is_function_ref_invocable_v = false;

template <typename signature_type, typename target_type, typename result_type, typename... args_type>
inline constexpr bool is_function_ref_invocable_v<signature_type, target_type, result_type(args_type...)> =
    qualified_function_target<result_type, target_type, args_type...> &&
    (!function_signature<signature_type>::is_noexcept || std::is_nothrow_invocable_r_v<result_type, target_type, args_type...>);

template <typename signature_type, typename callable_type>
using function_ref_qualified_callable = std::conditional_t<
    function_signature<signature_type>::is_const,
    const std::remove_reference_t<callable_type>,
    callable_type>;

template <typename signature_type, typename plain_signature = typename function_signature<signature_type>::plain_type>
class function_ref_base;

template <typename signature_type, typename result_type, typename... args_type>
class function_ref_base<signature_type, result_type(args_type...)> {
    using signature_traits = function_signature<signature_type>;
    static constexpr bool is_noexcept = signature_traits::is_noexcept;

public:
    using invoke_type = typename signature_traits::invoke_type;

    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    result_type operator()(args_type... args) const noexcept(is_noexcept) {
        if (invoke_ == nullptr) {
            std::terminate();
        }
        return invoke_(target_, std::forward<args_type>(args)...);
    }

protected:
    constexpr function_ref_base() noexcept = default;
    constexpr function_ref_base(void* target, invoke_type invoke) noexcept :
        target_(invoke != nullptr ? target : nullptr),
        invoke_(invoke) {}

    template <typename fn_type>
    static result_type invoke_function_ptr(void* target, args_type&&... args) noexcept(is_noexcept) {
        if constexpr (std::is_void_v<result_type>) {
            static_cast<void>((*std::bit_cast<fn_type*>(target))(std::forward<args_type>(args)...));
        } else {
            return (*std::bit_cast<fn_type*>(target))(std::forward<args_type>(args)...);
        }
    }

    template <typename callable_type>
    static result_type invoke_callable(void* target, args_type&&... args) noexcept(is_noexcept) {
        if constexpr (std::is_void_v<result_type>) {
            static_cast<void>(std::invoke(*static_cast<callable_type*>(target), std::forward<args_type>(args)...));
        } else {
            return std::invoke(*static_cast<callable_type*>(target), std::forward<args_type>(args)...);
        }
    }

    template <typename owner_signature>
    static result_type invoke_owner(void* target, args_type&&... args) noexcept(is_noexcept) {
        const auto& owner = *static_cast<const move_only_function<owner_signature>*>(target);
        const auto invoke = function_access::invoke<owner_signature>(owner);
        if (invoke == nullptr) {
            std::terminate();
        }
        return invoke(function_access::object(owner), std::forward<args_type>(args)...);
    }

    template <typename member_type, typename object_type>
    static constexpr bool accepts_member =
        qualified_function_target<result_type, member_type, object_type&, args_type...> &&
        (!is_noexcept || std::is_nothrow_invocable_r_v<result_type, member_type, object_type&, args_type...>);

    template <auto member, typename object_type>
    static result_type invoke_member(void* target, args_type&&... args) noexcept(is_noexcept) {
        auto& object = *static_cast<object_type*>(target);
        if constexpr (std::is_void_v<result_type>) {
            static_cast<void>(std::invoke(member, object, std::forward<args_type>(args)...));
        } else {
            return std::invoke(member, object, std::forward<args_type>(args)...);
        }
    }

    template <auto function_value>
    static result_type invoke_nontype(void*, args_type&&... args) noexcept(is_noexcept) {
        if constexpr (std::is_void_v<result_type>) {
            static_cast<void>(function_value(std::forward<args_type>(args)...));
        } else {
            return function_value(std::forward<args_type>(args)...);
        }
    }

    [[nodiscard]] friend constexpr bool operator==(const function_ref_base&, const function_ref_base&) noexcept = default;

    void* target_{nullptr};
    invoke_type invoke_{nullptr};
};

}  // namespace detail

template <typename other_signature, typename signature_type>
concept convertible_function_ref_signature = detail::is_convertible_function_ref_signature_v<other_signature, signature_type>;

template <typename owner_signature, typename signature_type>
concept mutable_function_ref_owner_signature = detail::is_function_ref_owner_signature_v<owner_signature, signature_type, false>;

template <typename owner_signature, typename signature_type>
concept const_function_ref_owner_signature = detail::is_function_ref_owner_signature_v<owner_signature, signature_type, true>;

template <typename signature_type, typename fn_type>
concept function_ref_function_target =
    detail::valid_function_ref_signature<signature_type> &&
    std::is_function_v<fn_type> &&
    detail::is_function_ref_invocable_v<signature_type, fn_type*>;

template <typename signature_type, typename callable_type>
concept function_ref_callable_target =
    detail::valid_function_ref_signature<signature_type> &&
    (!detail::is_function_ref_v<std::remove_cvref_t<callable_type>>) &&
    (!detail::is_move_only_function_v<std::remove_cvref_t<callable_type>>) &&
    (!detail::is_function_pointer_v<std::remove_cvref_t<callable_type>>) &&
    (!std::is_member_pointer_v<std::remove_cvref_t<callable_type>>) &&
    std::is_object_v<std::remove_reference_t<callable_type>> &&
    detail::is_function_ref_invocable_v<signature_type, detail::function_ref_qualified_callable<signature_type, callable_type>&>;

template <typename callable_type>
concept function_ref_non_borrowing_rvalue =
    (!std::is_lvalue_reference_v<callable_type>) &&
    (!detail::is_function_ref_v<std::remove_cvref_t<callable_type>>) &&
    (!std::same_as<std::remove_cvref_t<callable_type>, std::nullptr_t>) &&
    (!detail::is_function_pointer_v<std::remove_cvref_t<callable_type>>) &&
    (!detail::is_move_only_function_v<std::remove_cvref_t<callable_type>>);

template <typename signature_type, auto function_value>
concept function_ref_nontype_target =
    detail::valid_function_ref_signature<signature_type> &&
    (!std::is_member_pointer_v<decltype(function_value)>) &&
    detail::is_function_ref_invocable_v<signature_type, decltype(function_value)>;

// Non-owning, allocation-free callable view. Borrows an lvalue callable object,
// free function reference/pointer, or move_only_function wrapper without
// extending lifetime; rvalue callables are rejected at compile time.
template <typename signature_type>
class function_ref final : private detail::function_ref_base<signature_type> {
    using base_type = detail::function_ref_base<signature_type>;

public:
    using invoke_type = typename base_type::invoke_type;
    using base_type::operator();

    constexpr function_ref() noexcept = default;
    constexpr function_ref(std::nullptr_t) noexcept {}

    template <typename other_signature>
        requires convertible_function_ref_signature<other_signature, signature_type>
    constexpr function_ref(const function_ref<other_signature>& other) noexcept :
        base_type(other.raw_target(), other.raw_invoke()) {}

    template <typename owner_signature>
        requires mutable_function_ref_owner_signature<owner_signature, signature_type>
    function_ref(move_only_function<owner_signature>& owner RUVIA_LIFETIMEBOUND) noexcept {
        bind_owner(owner);
    }

    template <typename owner_signature>
        requires const_function_ref_owner_signature<owner_signature, signature_type>
    function_ref(const move_only_function<owner_signature>& owner RUVIA_LIFETIMEBOUND) noexcept {
        bind_owner(owner);
    }

    template <typename owner_signature>
    function_ref(move_only_function<owner_signature>&&) = delete;
    template <typename owner_signature>
    function_ref(const move_only_function<owner_signature>&&) = delete;

    template <typename fn_type>
        requires function_ref_function_target<signature_type, fn_type>
    function_ref(fn_type* fn) noexcept {
        static_assert(sizeof(fn_type*) == sizeof(void*));
        if (fn != nullptr) {
            this->target_ = std::bit_cast<void*>(fn);
            this->invoke_ = &base_type::template invoke_function_ptr<fn_type>;
        }
    }

    template <typename fn_type>
        requires function_ref_function_target<signature_type, fn_type>
    function_ref(fn_type& fn) noexcept :
        function_ref(&fn) {}

    template <typename callable_type>
        requires function_ref_callable_target<signature_type, callable_type>
    constexpr function_ref(callable_type& callable RUVIA_LIFETIMEBOUND) noexcept :
        base_type(
            const_cast<void*>(static_cast<const void*>(std::addressof(callable))),
            &base_type::template invoke_callable<detail::function_ref_qualified_callable<signature_type, callable_type>>) {}

    template <typename callable_type>
        requires function_ref_non_borrowing_rvalue<callable_type>
    function_ref(callable_type&&) = delete;

    template <auto function_value>
        requires function_ref_nontype_target<signature_type, function_value>
    [[nodiscard]] static constexpr function_ref from_function() noexcept {
        return function_ref(nullptr, &base_type::template invoke_nontype<function_value>);
    }

    // The member is part of the thunk, not a borrowed member-pointer object.
    template <auto member, typename object_type>
        requires(std::is_member_function_pointer_v<decltype(member)> && member != nullptr &&
            base_type::template accepts_member<decltype(member), detail::function_ref_qualified_callable<signature_type, object_type>>)
    [[nodiscard]] static constexpr function_ref from_member(object_type& object RUVIA_LIFETIMEBOUND) noexcept {
        using target_type = detail::function_ref_qualified_callable<signature_type, object_type>;
        return function_ref(const_cast<void*>(static_cast<const volatile void*>(std::addressof(object))), &base_type::template invoke_member<member, target_type>);
    }

    template <auto member, typename object_type>
    static function_ref from_member(const object_type&&) = delete;

    [[nodiscard]] static constexpr function_ref from_raw(void* target, invoke_type invoke) noexcept {
        return function_ref(invoke != nullptr ? target : nullptr, invoke);
    }

    [[nodiscard]] constexpr explicit operator bool() const noexcept {
        return this->invoke_ != nullptr;
    }

    [[nodiscard]] constexpr void* raw_target() const noexcept {
        return this->target_;
    }

    [[nodiscard]] constexpr invoke_type raw_invoke() const noexcept {
        return this->invoke_;
    }

    [[nodiscard]] friend constexpr bool operator==(function_ref, function_ref) noexcept = default;
    [[nodiscard]] friend constexpr bool operator==(function_ref value, std::nullptr_t) noexcept {
        return !value;
    }

private:
    constexpr function_ref(void* target, invoke_type invoke) noexcept :
        base_type(target, invoke) {}

    template <typename owner_signature>
    void bind_owner(const move_only_function<owner_signature>& owner) noexcept {
        if (owner) {
            this->target_ = const_cast<void*>(static_cast<const void*>(std::addressof(owner)));
            this->invoke_ = &base_type::template invoke_owner<owner_signature>;
        }
    }
};

static_assert(sizeof(function_ref<void()>) == 2 * sizeof(void*));
static_assert(std::is_trivially_copyable_v<function_ref<void()>>);

}  // namespace ruvia
