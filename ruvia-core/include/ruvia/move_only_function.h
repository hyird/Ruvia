#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <new>
#include <type_traits>
#include <utility>

namespace ruvia {

template <typename signature_type>
class move_only_function;

template <typename signature_type>
class function_ref;

inline constexpr std::size_t move_only_function_inline_size = 3 * sizeof(void*);
inline constexpr std::size_t move_only_function_inline_alignment = alignof(std::max_align_t);

template <typename stored_type>
inline constexpr bool move_only_function_fits_inline =
    sizeof(stored_type) <= move_only_function_inline_size &&
    alignof(stored_type) <= move_only_function_inline_alignment &&
    std::is_nothrow_move_constructible_v<stored_type>;

namespace detail {

enum class function_ref_qualifier : std::uint8_t {
    none,
    lvalue,
    rvalue,
};

struct function_access;

template <typename value_type>
inline constexpr bool is_move_only_function_v = false;

template <typename signature_type>
inline constexpr bool is_move_only_function_v<move_only_function<signature_type>> = true;

template <typename value_type>
inline constexpr bool is_function_ref_v = false;

template <typename signature_type>
inline constexpr bool is_function_ref_v<function_ref<signature_type>> = true;

template <typename value_type>
inline constexpr bool is_std_function_v = false;

template <typename signature_type>
inline constexpr bool is_std_function_v<std::function<signature_type>> = true;

template <typename value_type>
inline constexpr bool is_reference_wrapper_v = false;

template <typename wrapped_type>
inline constexpr bool is_reference_wrapper_v<std::reference_wrapper<wrapped_type>> = true;

template <typename fn_type>
[[nodiscard]] constexpr bool is_null_callable(const fn_type& fn) noexcept {
    using value_type = std::remove_cvref_t<fn_type>;
    if constexpr (std::same_as<value_type, std::nullptr_t>) {
        return true;
    } else if constexpr (std::is_pointer_v<value_type> || std::is_member_pointer_v<value_type>) {
        return fn == nullptr;
    } else if constexpr (is_move_only_function_v<value_type> || is_function_ref_v<value_type> || is_std_function_v<value_type>) {
        return !static_cast<bool>(fn);
    } else if constexpr (is_reference_wrapper_v<value_type>) {
        return is_null_callable(fn.get());
    } else {
        return false;
    }
}

template <typename result_type, typename qualified_fn_type, typename... args_type>
concept qualified_function_target =
    std::is_invocable_r_v<result_type, qualified_fn_type, args_type...> &&
    (!std::is_reference_v<result_type> ||
        (std::is_reference_v<std::invoke_result_t<qualified_fn_type, args_type...>> &&
            std::is_convertible_v<
                std::add_pointer_t<std::remove_reference_t<std::invoke_result_t<qualified_fn_type, args_type...>>>,
                std::add_pointer_t<std::remove_reference_t<result_type>>>));

template <typename stored_type, bool is_const, function_ref_qualifier ref_qualifier>
using function_invoked_target = std::conditional_t<
    ref_qualifier == function_ref_qualifier::rvalue,
    std::conditional_t<is_const, const stored_type&&, stored_type&&>,
    std::conditional_t<is_const, const stored_type&, stored_type&>>;

template <typename result_type, typename stored_type, bool is_const, function_ref_qualifier ref_qualifier, bool is_noexcept, typename... args_type>
concept move_only_function_invocable =
    qualified_function_target<result_type, function_invoked_target<stored_type, is_const, ref_qualifier>, args_type...> &&
    (!is_noexcept || std::is_nothrow_invocable_r_v<result_type, function_invoked_target<stored_type, is_const, ref_qualifier>, args_type...>) &&
    (ref_qualifier != function_ref_qualifier::none ||
        (qualified_function_target<result_type, std::conditional_t<is_const, const stored_type, stored_type>, args_type...> &&
            (!is_noexcept || std::is_nothrow_invocable_r_v<result_type, std::conditional_t<is_const, const stored_type, stored_type>, args_type...>)));

template <typename signature_type>
struct function_signature;

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...)> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...);
    static constexpr bool is_const = false;
    static constexpr bool is_noexcept = false;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::none;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) noexcept> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...) noexcept;
    static constexpr bool is_const = false;
    static constexpr bool is_noexcept = true;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::none;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) const> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...);
    static constexpr bool is_const = true;
    static constexpr bool is_noexcept = false;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::none;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) const noexcept> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...) noexcept;
    static constexpr bool is_const = true;
    static constexpr bool is_noexcept = true;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::none;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) &> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...);
    static constexpr bool is_const = false;
    static constexpr bool is_noexcept = false;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::lvalue;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) & noexcept> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...) noexcept;
    static constexpr bool is_const = false;
    static constexpr bool is_noexcept = true;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::lvalue;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) const&> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...);
    static constexpr bool is_const = true;
    static constexpr bool is_noexcept = false;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::lvalue;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) const & noexcept> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...) noexcept;
    static constexpr bool is_const = true;
    static constexpr bool is_noexcept = true;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::lvalue;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) &&> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...);
    static constexpr bool is_const = false;
    static constexpr bool is_noexcept = false;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::rvalue;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) && noexcept> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...) noexcept;
    static constexpr bool is_const = false;
    static constexpr bool is_noexcept = true;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::rvalue;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) const&&> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...);
    static constexpr bool is_const = true;
    static constexpr bool is_noexcept = false;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::rvalue;
};

template <typename result_type, typename... args_type>
struct function_signature<result_type(args_type...) const && noexcept> final {
    using plain_type = result_type(args_type...);
    using invoke_type = result_type (*)(void*, args_type&&...) noexcept;
    static constexpr bool is_const = true;
    static constexpr bool is_noexcept = true;
    static constexpr function_ref_qualifier ref_qualifier = function_ref_qualifier::rvalue;
};

template <typename signature_type>
inline constexpr bool consumes_reference_result = false;

template <typename result_type, typename... args_type>
inline constexpr bool consumes_reference_result<result_type(args_type...) &&> = std::is_reference_v<result_type>;

template <typename result_type, typename... args_type>
inline constexpr bool consumes_reference_result<result_type(args_type...) && noexcept> = std::is_reference_v<result_type>;

template <typename signature_type>
concept supported_move_only_function_signature =
    requires { typename function_signature<signature_type>::plain_type; } && !consumes_reference_result<signature_type>;

[[nodiscard]] constexpr bool compatible_function_qualifiers(
    bool from_const,
    function_ref_qualifier from_ref,
    bool from_noexcept,
    bool to_const,
    function_ref_qualifier to_ref,
    bool to_noexcept) noexcept {
    if (to_noexcept && !from_noexcept) {
        return false;
    }
    if (from_const && from_ref != function_ref_qualifier::rvalue) {
        return true;
    }
    if (!from_const && from_ref == function_ref_qualifier::none) {
        return !to_const;
    }
    if (from_const && from_ref == function_ref_qualifier::rvalue) {
        return to_ref == function_ref_qualifier::rvalue;
    }
    return !to_const && to_ref == from_ref;
}

template <typename other_signature, typename signature_type>
inline constexpr bool is_adoptable_move_only_signature_v = false;

template <typename other_signature, typename signature_type>
    requires supported_move_only_function_signature<other_signature> && supported_move_only_function_signature<signature_type>
inline constexpr bool is_adoptable_move_only_signature_v<other_signature, signature_type> =
    (!std::same_as<other_signature, signature_type>) &&
    std::same_as<typename function_signature<other_signature>::plain_type, typename function_signature<signature_type>::plain_type> &&
    compatible_function_qualifiers(
        function_signature<other_signature>::is_const,
        function_signature<other_signature>::ref_qualifier,
        function_signature<other_signature>::is_noexcept,
        function_signature<signature_type>::is_const,
        function_signature<signature_type>::ref_qualifier,
        function_signature<signature_type>::is_noexcept);

template <typename signature_type, typename fn_type, typename plain_signature = typename function_signature<signature_type>::plain_type>
inline constexpr bool is_move_only_function_target_v = false;

template <typename signature_type, typename fn_type, typename result_type, typename... args_type>
inline constexpr bool is_move_only_function_target_v<signature_type, fn_type, result_type(args_type...)> =
    std::constructible_from<std::decay_t<fn_type>, fn_type&&> &&
    move_only_function_invocable<
        result_type,
        std::decay_t<fn_type>,
        function_signature<signature_type>::is_const,
        function_signature<signature_type>::ref_qualifier,
        function_signature<signature_type>::is_noexcept,
        args_type...>;

template <typename signature_type, typename fn_type>
inline constexpr bool move_only_function_borrow_safe_input =
    !std::same_as<std::remove_cvref_t<fn_type>, move_only_function<signature_type>> &&
    move_only_function_fits_inline<std::decay_t<fn_type>> &&
    std::is_trivially_constructible_v<std::decay_t<fn_type>, fn_type&&> &&
    std::is_trivially_move_constructible_v<std::decay_t<fn_type>> &&
    std::is_trivially_destructible_v<std::decay_t<fn_type>>;

template <typename plain_type>
struct move_only_function_operations;

template <typename result_type, typename... args_type>
struct move_only_function_operations<result_type(args_type...)> final {
    using invoke_type = result_type (*)(void*, args_type&&...);
    using nothrow_invoke_type = result_type (*)(void*, args_type&&...) noexcept;

    invoke_type invoke_ = nullptr;
    nothrow_invoke_type nothrow_invoke_ = nullptr;
    void (*destroy_)(void*) noexcept = nullptr;
    void* (*move_)(void*, void*) noexcept = nullptr;
};

template <typename plain_type>
struct move_only_function_storage;

template <typename result_type, typename... args_type>
struct move_only_function_storage<result_type(args_type...)> {
    using operations = move_only_function_operations<result_type(args_type...)>;

    move_only_function_storage() noexcept = default;
    ~move_only_function_storage() {
        reset();
    }

    move_only_function_storage(const move_only_function_storage&) = delete;
    move_only_function_storage& operator=(const move_only_function_storage&) = delete;

    void reset() noexcept {
        // User destruction may reset or destroy this wrapper again.
        const auto* const operations_value = std::exchange(operations_, nullptr);
        void* const object_value = std::exchange(object_, nullptr);
        if (operations_value != nullptr) {
            operations_value->destroy_(object_value);
        }
    }

    void move_from(move_only_function_storage& other) noexcept {
        // Moving or retiring the target may destroy its source wrapper.
        const auto* const operations_value = std::exchange(other.operations_, nullptr);
        void* const object_value = std::exchange(other.object_, nullptr);
        if (operations_value == nullptr) {
            return;
        }
        object_ = operations_value->move_ ? operations_value->move_(object_value, storage_.data()) : object_value;
        operations_ = operations_value;
    }

    alignas(move_only_function_inline_alignment) std::array<std::byte, move_only_function_inline_size> storage_;
    void* object_{nullptr};
    const operations* operations_{nullptr};
};

template <typename signature_type, typename plain_signature = typename function_signature<signature_type>::plain_type>
class move_only_function_base;

template <typename signature_type, typename result_type, typename... args_type>
class move_only_function_base<signature_type, result_type(args_type...)> : protected move_only_function_storage<result_type(args_type...)> {
    using storage_base = move_only_function_storage<result_type(args_type...)>;
    using operations = typename storage_base::operations;
    using signature_traits = function_signature<signature_type>;
    static constexpr bool is_const = signature_traits::is_const;
    static constexpr bool is_noexcept = signature_traits::is_noexcept;
    static constexpr function_ref_qualifier ref_qualifier = signature_traits::ref_qualifier;

public:
    // The value-parameter signature and cv/ref qualifiers mirror C++23
    // std::move_only_function; const invokes via const&, default non-const
    // invokes via mutable &, and && consumes the wrapper on invocation.
    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    result_type operator()(args_type... args) noexcept(is_noexcept)
        requires(!is_const && ref_qualifier == function_ref_qualifier::none)
    {
        return call_borrowed(std::forward<args_type>(args)...);
    }

    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    result_type operator()(args_type... args) const noexcept(is_noexcept)
        requires(is_const && ref_qualifier == function_ref_qualifier::none)
    {
        return call_borrowed(std::forward<args_type>(args)...);
    }

    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    result_type operator()(args_type... args) & noexcept(is_noexcept)
        requires(!is_const && ref_qualifier == function_ref_qualifier::lvalue)
    {
        return call_borrowed(std::forward<args_type>(args)...);
    }

    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    result_type operator()(args_type... args) const& noexcept(is_noexcept)
        requires(is_const && ref_qualifier == function_ref_qualifier::lvalue)
    {
        return call_borrowed(std::forward<args_type>(args)...);
    }

    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    result_type operator()(args_type... args) && noexcept(is_noexcept)
        requires(!is_const && ref_qualifier == function_ref_qualifier::rvalue)
    {
        return call_consumed(std::forward<args_type>(args)...);
    }

    // NOLINTNEXTLINE(performance-unnecessary-value-param)
    result_type operator()(args_type... args) const&& noexcept(is_noexcept)
        requires(is_const && ref_qualifier == function_ref_qualifier::rvalue)
    {
        return call_borrowed(std::forward<args_type>(args)...);
    }

protected:
    move_only_function_base() noexcept = default;
    ~move_only_function_base() = default;

    move_only_function_base(const move_only_function_base&) = delete;
    move_only_function_base& operator=(const move_only_function_base&) = delete;

    template <typename fn_type>
    void emplace_target(fn_type&& fn) noexcept(move_only_function_fits_inline<std::decay_t<fn_type>> && std::is_nothrow_constructible_v<std::decay_t<fn_type>, fn_type&&>) {
        if (is_null_callable(fn)) {
            return;
        }
        construct_target<std::decay_t<fn_type>>(std::forward<fn_type>(fn));
    }

private:
    friend struct function_access;

    template <typename stored_type, typename... ctor_arg_types>
    void construct_target(ctor_arg_types&&... args) noexcept(move_only_function_fits_inline<stored_type> && std::is_nothrow_constructible_v<stored_type, ctor_arg_types&&...>) {
        if constexpr (move_only_function_fits_inline<stored_type>) {
            this->object_ = ::new (this->storage_.data()) stored_type(std::forward<ctor_arg_types>(args)...);
            this->operations_ = &inline_operations<stored_type>;
        } else {
            this->object_ = new stored_type(std::forward<ctor_arg_types>(args)...);
            this->operations_ = &heap_operations<stored_type>;
        }
    }

    template <typename stored_type>
    static result_type invoke_throwing(void* object, args_type&&... args) {
        using target_type = function_invoked_target<stored_type, is_const, ref_qualifier>;
        using object_type = std::conditional_t<is_const, const stored_type, stored_type>;
        if constexpr (std::is_void_v<result_type>) {
            static_cast<void>(std::invoke(static_cast<target_type>(*static_cast<object_type*>(object)), std::forward<args_type>(args)...));
        } else {
            return std::invoke(static_cast<target_type>(*static_cast<object_type*>(object)), std::forward<args_type>(args)...);
        }
    }

    template <typename stored_type>
    static result_type invoke_nothrow(void* object, args_type&&... args) noexcept {
        using target_type = function_invoked_target<stored_type, is_const, ref_qualifier>;
        using object_type = std::conditional_t<is_const, const stored_type, stored_type>;
        if constexpr (std::is_void_v<result_type>) {
            static_cast<void>(std::invoke(static_cast<target_type>(*static_cast<object_type*>(object)), std::forward<args_type>(args)...));
        } else {
            return std::invoke(static_cast<target_type>(*static_cast<object_type*>(object)), std::forward<args_type>(args)...);
        }
    }

    template <typename stored_type>
    static constexpr typename operations::nothrow_invoke_type select_nothrow_invoke() noexcept {
        if constexpr (is_noexcept) {
            return &invoke_nothrow<stored_type>;
        } else {
            return nullptr;
        }
    }

    result_type call_borrowed(args_type&&... args) const noexcept(is_noexcept) {
        if (this->operations_ == nullptr) {
            std::terminate();
        }
        if constexpr (is_noexcept) {
            return this->operations_->nothrow_invoke_(this->object_, std::forward<args_type>(args)...);
        } else {
            return this->operations_->invoke_(this->object_, std::forward<args_type>(args)...);
        }
    }

    result_type call_consumed(args_type&&... args) noexcept(is_noexcept) {
        if (this->operations_ == nullptr) {
            std::terminate();
        }
        storage_base consumed;
        consumed.move_from(*this);
        if constexpr (is_noexcept) {
            return consumed.operations_->nothrow_invoke_(consumed.object_, std::forward<args_type>(args)...);
        } else {
            return consumed.operations_->invoke_(consumed.object_, std::forward<args_type>(args)...);
        }
    }

    template <typename stored_type>
    static void destroy_inline(void* object) noexcept {
        static_cast<stored_type*>(object)->~stored_type();
    }

    template <typename stored_type>
    static void* move_inline(void* source_value, void* destination) noexcept {
        auto* stored = static_cast<stored_type*>(source_value);
        auto* moved = ::new (destination) stored_type(std::move(*stored));
        stored->~stored_type();
        return moved;
    }

    template <typename stored_type>
    static void destroy_heap(void* object) noexcept {
        delete static_cast<stored_type*>(object);
    }

    // The members of operations are initialized explicitly rather than left to
    // default construction: the operation tables are const static aggregates, and
    // MSVC reports C4268 when such an object is zero-filled by a compiler
    // generated default constructor. Aggregate initialization is unaffected.
    template <typename stored_type>
    static inline constexpr operations inline_operations{
        &invoke_throwing<stored_type>,
        select_nothrow_invoke<stored_type>(),
        &destroy_inline<stored_type>,
        &move_inline<stored_type>,
    };

    // move_from() relocates only inline storage; heap targets keep their pointer.
    template <typename stored_type>
    static inline constexpr operations heap_operations{
        &invoke_throwing<stored_type>,
        select_nothrow_invoke<stored_type>(),
        &destroy_heap<stored_type>,
        nullptr,
    };
};

}  // namespace detail

template <typename signature_type, typename fn_type>
concept move_only_function_target =
    detail::supported_move_only_function_signature<signature_type> &&
    detail::is_move_only_function_target_v<signature_type, fn_type>;

template <typename other_signature, typename signature_type>
concept convertible_move_only_function_signature = detail::is_adoptable_move_only_signature_v<other_signature, signature_type>;

template <typename signature_type>
    requires detail::supported_move_only_function_signature<signature_type>
class move_only_function<signature_type> final : private detail::move_only_function_base<signature_type> {
    using base_type = detail::move_only_function_base<signature_type>;

public:
    using base_type::operator();

    move_only_function() noexcept = default;
    move_only_function(std::nullptr_t) noexcept {}

    template <typename other_signature>
        requires convertible_move_only_function_signature<other_signature, signature_type>
    move_only_function(move_only_function<other_signature>&& other) noexcept {
        this->move_from(other);
    }

    // 引用签名只接受直接返回兼容引用的目标（允许 cv 与派生到基类转换），
    // 不从返回值或转换临时量生成引用。自定义转换须由显式返回引用的 lambda
    // 完成；目标负责被引用对象的寿命。值签名仍允许正常隐式结果转换；void 签
    // 名接受任意可调用返回值并丢弃结果。
    template <typename fn_type>
        requires(!std::same_as<std::remove_cvref_t<fn_type>, move_only_function>) && move_only_function_target<signature_type, fn_type>
    move_only_function(fn_type&& fn) noexcept(move_only_function_fits_inline<std::decay_t<fn_type>> && std::is_nothrow_constructible_v<std::decay_t<fn_type>, fn_type&&>) {
        this->emplace_target(std::forward<fn_type>(fn));
    }

    ~move_only_function() = default;

    move_only_function(const move_only_function&) = delete;
    move_only_function& operator=(const move_only_function&) = delete;

    move_only_function(move_only_function&& other) noexcept {
        this->move_from(other);
    }

    move_only_function& operator=(move_only_function&& other) noexcept {
        if (this != &other) {
            if (this->operations_ == nullptr) {
                this->move_from(other);
            } else {
                // Extract a source the old target may own before retiring it.
                move_only_function incoming(std::move(other));
                // Retire inline targets outside this wrapper's storage, and
                // commit before destruction so reentrant assignments win.
                move_only_function retired(std::move(*this));
                this->move_from(incoming);
                // Evaluate the return before retirement can destroy this wrapper.
                return *this;
            }
        }
        return *this;
    }

    move_only_function& operator=(std::nullptr_t) noexcept {
        return *this = move_only_function{};
    }

    [[nodiscard]] explicit operator bool() const noexcept {
        return this->operations_ != nullptr;
    }

    [[nodiscard]] friend bool operator==(const move_only_function& fn, std::nullptr_t) noexcept {
        return !fn;
    }

private:
    template <typename>
    friend class move_only_function;
    friend struct detail::function_access;
};

namespace detail {

struct function_access final {
    // Only for exclusive queue storage that cannot be rebound by the target's
    // destructor. Ordinary assignment must retire inline targets separately.
    static void retire_task(move_only_function<void()>& task) noexcept {
        task.reset();
    }

    // Direct in-place teardown for non-reentrant internal slots (e.g. dying
    // stop_registration) without moving an inline target to a temporary first.
    template <typename signature_type>
    static void retire(move_only_function<signature_type>& fn) noexcept {
        fn.reset();
    }

    template <typename owner_signature, typename stored_type, typename... ctor_arg_types>
    [[nodiscard]] static move_only_function<owner_signature> make(ctor_arg_types&&... args) noexcept(move_only_function_fits_inline<stored_type> && std::is_nothrow_constructible_v<stored_type, ctor_arg_types&&...>) {
        move_only_function<owner_signature> owner;
        owner.template construct_target<stored_type>(std::forward<ctor_arg_types>(args)...);
        return owner;
    }

    template <typename owner_signature>
    [[nodiscard]] static void* object(const move_only_function<owner_signature>& owner) noexcept {
        return owner.object_;
    }

    template <typename target_signature, typename owner_signature>
    [[nodiscard]] static typename function_signature<target_signature>::invoke_type invoke(const move_only_function<owner_signature>& owner) noexcept {
        if (owner.operations_ == nullptr) {
            return nullptr;
        }
        if constexpr (function_signature<target_signature>::is_noexcept) {
            return owner.operations_->nothrow_invoke_;
        } else {
            return owner.operations_->invoke_;
        }
    }
};

}  // namespace detail

}  // namespace ruvia
