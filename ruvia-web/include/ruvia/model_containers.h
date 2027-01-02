#pragma once

#include <algorithm>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/model_scalars.h"
#include "ruvia/utf8.h"

// Owning move-only model containers: ruvia::model_array, ruvia::model_boxed_array,
// ruvia::model_map_key, and ruvia::model_map.

namespace ruvia {

class mutable_json;
template <typename t_type>
class model_array;
template <typename t_type>
class model_boxed_array;
template <typename v_type>
class model_map;

namespace detail {

[[nodiscard]] std::uint64_t hash_map_key(std::string_view key) noexcept;
[[nodiscard]] std::size_t model_map_bucket_size(std::size_t needed_entries);

template <model_property kind, typename value_type, typename... ancestors>
inline constexpr bool contains_model_property<kind, model_array<value_type>, ancestors...> = contains_model_property<kind, std::remove_cvref_t<value_type>, ancestors...>;
template <model_property kind, typename value_type, typename... ancestors>
inline constexpr bool contains_model_property<kind, model_boxed_array<value_type>, ancestors...> = contains_model_property<kind, std::remove_cvref_t<value_type>, ancestors...>;
template <model_property kind, typename value_type, typename... ancestors>
inline constexpr bool contains_model_property<kind, model_map<value_type>, ancestors...> = contains_model_property<kind, std::remove_cvref_t<value_type>, ancestors...>;

template <typename value_type>
inline constexpr bool model_field_value<model_array<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;
template <typename value_type>
inline constexpr bool model_field_value<model_array<std::optional<value_type>>> = model_field_value<std::remove_cvref_t<value_type>> && !is_model_output_only<std::remove_cvref_t<value_type>>;
template <typename value_type>
inline constexpr bool model_field_value<model_boxed_array<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;
template <typename value_type>
inline constexpr bool model_field_value<model_map<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;

template <typename element_type>
struct ruvia_array_traits<model_array<element_type>> final : std::true_type {
    using value_type = element_type;
};

template <typename element_type>
struct ruvia_boxed_array_traits<model_boxed_array<element_type>> final : std::true_type {
    using value_type = element_type;
};

template <typename mapped_type>
struct ruvia_map_traits<model_map<mapped_type>> final : std::true_type {
    using value_type = mapped_type;
};

// Intercept implicit T -> optional<T> moves before they consume a possible
// ancestor of the destination array.
template <typename element_type, typename source_type>
concept wraps_model_move = is_optional_v<element_type> && !std::same_as<element_type, source_type> &&
    !std::is_scalar_v<source_type> && adopts_model_argument<element_type, source_type> && std::convertible_to<source_type&&, element_type>;

template <typename derived_type, typename element_type>
class model_sequence_mixin {
    static constexpr bool is_bool = std::same_as<element_type, bool>;
    static constexpr bool contiguous_bool = std::same_as<derived_type, model_array<bool>>;
    static constexpr bool is_boxed = is_ruvia_boxed_array<derived_type>;

public:
    [[nodiscard]] bool empty() const noexcept {
        return size() == 0;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        if constexpr (contiguous_bool) {
            return derived().size_;
        } else {
            return derived().items_.size();
        }
    }

    [[nodiscard]] element_type& operator[](std::size_t index) & noexcept RUVIA_LIFETIMEBOUND {
        return element_ref(derived(), index);
    }
    [[nodiscard]] const element_type& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return element_ref(derived(), index);
    }
    [[nodiscard]] const element_type& operator[](std::size_t) const&& = delete;

    [[nodiscard]] element_type& front() & noexcept RUVIA_LIFETIMEBOUND {
        return element_ref(derived(), 0);
    }
    [[nodiscard]] const element_type& front() const& noexcept RUVIA_LIFETIMEBOUND {
        return element_ref(derived(), 0);
    }
    [[nodiscard]] const element_type& front() const&& = delete;

    [[nodiscard]] element_type& back() & noexcept RUVIA_LIFETIMEBOUND {
        return element_ref(derived(), size() - 1);
    }
    [[nodiscard]] const element_type& back() const& noexcept RUVIA_LIFETIMEBOUND {
        return element_ref(derived(), size() - 1);
    }
    [[nodiscard]] const element_type& back() const&& = delete;

    [[nodiscard]] auto begin() & noexcept RUVIA_LIFETIMEBOUND {
        return iter_begin(derived());
    }
    [[nodiscard]] auto begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return iter_begin(derived());
    }
    void begin() const&& = delete;

    [[nodiscard]] auto end() & noexcept RUVIA_LIFETIMEBOUND {
        return iter_end(derived());
    }
    [[nodiscard]] auto end() const& noexcept RUVIA_LIFETIMEBOUND {
        return iter_end(derived());
    }
    void end() const&& = delete;

    void clear() & noexcept {
        if constexpr (contiguous_bool) {
            derived().size_ = 0;
        } else {
            derived().items_.clear();
        }
    }

    [[nodiscard]] derived_type clone() const
        requires(!contiguous_bool)
    {
        derived_type copy;
        copy.reserve(size());
        for (const auto& value : derived()) {
            copy.emplace_parsed(clone_model_value(value));
        }
        return copy;
    }

    void push_back(const element_type& value) &
        requires(!is_bool && !is_model_output_view<element_type>)
    {
        (void)derived().emplace_back(value);
    }
    void push_back(element_type&& value) &
        requires(!is_bool && !is_model_output_view<element_type>)
    {
        (void)derived().emplace_back(std::move(value));
    }
    template <typename source_type>
        requires((is_model_output_view<element_type> && safe_model_arguments<element_type, source_type&&>) || wraps_model_move<element_type, source_type> ||
            checked_model_conversion<element_type, source_type> || checked_optional_conversion<element_type, source_type>)
    void push_back(source_type&& value) & {
        (void)derived().emplace_back(std::forward<source_type>(value));
    }
    template <std::same_as<bool> bool_type>
    void push_back(bool_type value) &
        requires(is_bool)
    {
        (void)derived().emplace_back(value);
    }

    friend bool operator==(const derived_type& left, const derived_type& right) noexcept(contiguous_bool) {
        if constexpr (contiguous_bool) {
            return left.equals(right);
        } else {
            return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin(), model_values_equal<element_type>);
        }
    }

protected:
    model_sequence_mixin() noexcept = default;
    model_sequence_mixin(const model_sequence_mixin&) = delete;
    model_sequence_mixin& operator=(const model_sequence_mixin&) = delete;
    model_sequence_mixin(model_sequence_mixin&&) noexcept = default;
    model_sequence_mixin& operator=(model_sequence_mixin&&) noexcept = default;
    ~model_sequence_mixin() = default;

private:
    [[nodiscard]] derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    [[nodiscard]] const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }

    template <typename self_type>
    [[nodiscard]] static decltype(auto) element_ref(self_type& self, std::size_t index) noexcept {
        if constexpr (contiguous_bool) {
            return (self.data_[index]);
        } else if constexpr (is_boxed) {
            return (*self.items_[index]);
        } else {
            return (self.items_[index]);
        }
    }

    template <typename self_type>
    [[nodiscard]] static auto iter_begin(self_type& self) noexcept {
        if constexpr (contiguous_bool) {
            return self.data();
        } else if constexpr (is_boxed) {
            return std::conditional_t<std::is_const_v<self_type>, typename derived_type::const_iterator, typename derived_type::iterator>(self.items_.begin());
        } else {
            return self.items_.begin();
        }
    }

    template <typename self_type>
    [[nodiscard]] static auto iter_end(self_type& self) noexcept {
        if constexpr (contiguous_bool) {
            return self.data() + self.size_;
        } else if constexpr (is_boxed) {
            return std::conditional_t<std::is_const_v<self_type>, typename derived_type::const_iterator, typename derived_type::iterator>(self.items_.end());
        } else {
            return self.items_.end();
        }
    }
};

}  // namespace detail

template <typename t_type>
class model_array final : public detail::model_sequence_mixin<model_array<t_type>, t_type> {
    static constexpr bool nothrow_move_assign = detail::nothrow_model_move_leaf<t_type>;

public:
    using value_type = t_type;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = t_type&;
    using const_reference = const t_type&;
    using iterator = typename std::vector<t_type>::iterator;
    using const_iterator = typename std::vector<t_type>::const_iterator;

    model_array() noexcept = default;

    template <std::same_as<std::vector<t_type>> vector_type>
    explicit model_array(vector_type&& items) noexcept :
        items_(std::move(items)) {}

    model_array(const model_array&) = delete;
    model_array& operator=(const model_array&) = delete;

    model_array(model_array&& other) noexcept :
        items_(std::move(other.items_)) {
        other.items_.clear();
    }

    model_array& operator=(model_array&& other) noexcept(nothrow_move_assign) {
        if (this != &other) {
            assign(std::move(other.items_));
        }
        return *this;
    }

    ~model_array() = default;

    [[nodiscard]] size_type capacity() const noexcept {
        return items_.capacity();
    }

    void reserve(size_type count) & {
        items_.reserve(count);
    }

    void resize(size_type count) &
        requires detail::safe_model_arguments<t_type>
    {
        items_.resize(count);
    }

    template <typename source_type>
        requires(detail::is_model_output_view<t_type> && detail::safe_model_arguments<t_type, source_type&&>)
    void resize(size_type count, source_type&& value) & {
        items_.resize(count, t_type(std::forward<source_type>(value)));
    }

    template <typename source_type>
        requires(detail::wraps_model_move<t_type, source_type> || detail::checked_model_conversion<t_type, source_type> || detail::checked_optional_conversion<t_type, source_type>)
    void resize(size_type count, source_type&& value) & {
        if (count <= this->size()) {
            if constexpr (detail::wraps_model_move<t_type, source_type>) {
                // Check ownership without consuming an unused fill value.
                (void)detail::prepare_model_element<t_type>(*this, std::move(value));
            }
            items_.resize(count);
            return;
        }
        grow_to(count, detail::prepare_model_element<t_type>(*this, std::forward<source_type>(value)));
    }

    void resize(size_type count, const t_type& value) &
        requires(!detail::is_model_output_view<t_type>)
    {
        if (count <= this->size()) {
            while (this->size() > count) {
                items_.pop_back();
            }
            return;
        }
        grow_to(count, detail::clone_model_value(value));
    }

    [[nodiscard]] t_type* data() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.data();
    }
    [[nodiscard]] const t_type* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.data();
    }
    const t_type* data() const&& = delete;

    [[nodiscard]] std::span<const t_type> items() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_;
    }
    std::span<const t_type> items() const&& = delete;

    template <std::same_as<std::vector<t_type>> vector_type>
    void assign(vector_type&& value) & noexcept(nothrow_move_assign) {
        detail::model_move_guard::reject_owned(value, this);
        auto moved = std::exchange(value, {});
        items_ = std::move(moved);
    }

    [[nodiscard]] std::vector<t_type> take_items() && noexcept {
        return std::exchange(items_, {});
    }

    template <typename... args_type>
        requires detail::safe_model_arguments<t_type, args_type&&...>
    reference emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        auto prepared = detail::prepare_model_element<t_type>(*this, std::forward<args_type>(args)...);
        return items_.emplace_back(std::move(prepared));
    }

private:
    friend class detail::model_sequence_mixin<model_array<t_type>, t_type>;
    friend struct detail::model_value_factory;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(!detail::nothrow_model_move_leaf<t_type>)
    {
        return detail::model_move_guard::owns(items_, address);
    }

    void grow_to(size_type count, t_type stable) {
        reserve(count);
        append_fill(count, stable);
    }

    template <typename source_type>
        requires std::same_as<t_type, std::optional<source_type>>
    void grow_to(size_type count, detail::pending_element_move<t_type, source_type> fill) {
        // An inner value can live in a slot that reserve relocates. Rebind it
        // by index and consume it only after every allocating clone succeeds.
        auto* source = std::addressof(fill.source_);
        if (count > capacity() && detail::address_within_range(source, data(), this->size() * sizeof(t_type))) {
            for (size_type i = 0; i < this->size(); ++i) {
                if (items_[i] && std::addressof(*items_[i]) == source) {
                    reserve(count);
                    append_fill(count, *items_[i]);
                    return;
                }
            }
        }
        reserve(count);
        append_fill(count, *source);
    }

    template <typename fill_type>
    void append_fill(size_type count, fill_type& stable) {
        const auto old_size = this->size();
        try {
            while (this->size() < count - 1) {
                items_.emplace_back(detail::clone_model_value(std::as_const(stable)));
            }
            items_.emplace_back(std::move(stable));
        } catch (...) {
            while (this->size() > old_size) {
                items_.pop_back();
            }
            throw;
        }
    }

    void emplace_parsed(t_type&& value) {
        items_.emplace_back(std::move(value));
    }

    std::vector<t_type> items_;
};

template <>
class model_array<bool> final : public detail::model_sequence_mixin<model_array<bool>, bool> {
public:
    using value_type = bool;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = bool&;
    using const_reference = const bool&;
    using iterator = bool*;
    using const_iterator = const bool*;

    model_array() noexcept = default;

    template <std::same_as<std::vector<bool>> vector_type>
    explicit model_array(vector_type&& items) {
        assign_vector(items);
    }

    model_array(const model_array&) = delete;
    model_array& operator=(const model_array&) = delete;

    model_array(model_array&& other) noexcept;
    model_array& operator=(model_array&& other) noexcept;

    ~model_array() = default;

    [[nodiscard]] model_array clone() const;

    [[nodiscard]] size_type capacity() const noexcept {
        return capacity_;
    }

    void reserve(size_type count) &;

    void resize(size_type count) &;

    void resize(size_type count, bool value) &;

    [[nodiscard]] bool* data() & noexcept RUVIA_LIFETIMEBOUND {
        return data_.get();
    }
    [[nodiscard]] const bool* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_.get();
    }
    const bool* data() const&& = delete;

    [[nodiscard]] std::span<const bool> items() const& noexcept RUVIA_LIFETIMEBOUND {
        return {data_.get(), size_};
    }
    std::span<const bool> items() const&& = delete;

    template <std::same_as<std::vector<bool>> vector_type>
    void assign(vector_type&& value) & {
        assign_vector(value);
    }

    [[nodiscard]] std::vector<bool> take_items() &&;

    template <typename... args_type>
    reference emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const bool prepared = detail::make_model_value<bool>(std::forward<args_type>(args)...);
        grow_for_append();
        data_[size_] = prepared;
        return data_[size_++];
    }

private:
    friend class detail::model_sequence_mixin<model_array<bool>, bool>;
    friend struct detail::model_value_factory;

    void assign_vector(std::vector<bool>& value);
    [[nodiscard]] bool equals(const model_array& other) const noexcept;
    void grow_for_append();
    void emplace_parsed(bool value);

    std::unique_ptr<bool[]> data_{};
    size_type size_{0};
    size_type capacity_{0};
};

namespace detail {

template <typename t_type>
inline constexpr bool adopts_model_argument<model_array<t_type>, std::vector<t_type>> = true;

// Boxed arrays and ordered maps expose different references, but both
// traverse a vector of storage slots. Keep arithmetic on those slots.
template <typename derived_type>
class model_iterator_operations {
public:
    using difference_type = std::ptrdiff_t;
    using iterator_category = std::random_access_iterator_tag;

    decltype(auto) operator[](difference_type n) const noexcept {
        return *(derived() + n);
    }
    derived_type& operator++() noexcept {
        ++derived().current_;
        return derived();
    }
    derived_type& operator--() noexcept {
        --derived().current_;
        return derived();
    }
    derived_type operator++(int) noexcept {
        auto old = derived();
        ++*this;
        return old;
    }
    derived_type operator--(int) noexcept {
        auto old = derived();
        --*this;
        return old;
    }
    derived_type& operator+=(difference_type n) noexcept {
        derived().current_ += n;
        return derived();
    }
    derived_type& operator-=(difference_type n) noexcept {
        derived().current_ -= n;
        return derived();
    }
    friend derived_type operator+(derived_type it, difference_type n) noexcept {
        return it += n;
    }
    friend derived_type operator+(difference_type n, derived_type it) noexcept {
        return it += n;
    }
    friend derived_type operator-(derived_type it, difference_type n) noexcept {
        return it -= n;
    }
    friend difference_type operator-(const derived_type& a, const derived_type& b) noexcept {
        return a.position() - b.position();
    }
    friend bool operator==(const derived_type& a, const derived_type& b) noexcept {
        return a.position() == b.position();
    }
    friend auto operator<=>(const derived_type& a, const derived_type& b) noexcept {
        return a.position() <=> b.position();
    }

protected:
    model_iterator_operations() noexcept = default;
    ~model_iterator_operations() = default;

private:
    derived_type& derived() noexcept {
        return static_cast<derived_type&>(*this);
    }
    const derived_type& derived() const noexcept {
        return static_cast<const derived_type&>(*this);
    }
    const auto& position() const noexcept {
        return derived().current_;
    }
};

}  // namespace detail

template <typename t_type>
class model_boxed_array final : public detail::model_sequence_mixin<model_boxed_array<t_type>, t_type> {
    static constexpr bool nothrow_move_assign = detail::nothrow_model_move_leaf<t_type>;

    template <bool const_value>
    class iterator_type final : public detail::model_iterator_operations<iterator_type<const_value>> {
        friend class detail::model_iterator_operations<iterator_type<const_value>>;
        template <bool>
        friend class iterator_type;

    public:
        using inner_iterator_type = std::conditional_t<const_value, typename std::vector<std::unique_ptr<t_type>>::const_iterator, typename std::vector<std::unique_ptr<t_type>>::iterator>;
        using value_type = t_type;
        using reference = std::conditional_t<const_value, const t_type&, t_type&>;
        using pointer = std::conditional_t<const_value, const t_type*, t_type*>;

        iterator_type() noexcept = default;

        explicit iterator_type(inner_iterator_type current) noexcept :
            current_(current) {}

        template <bool other_const>
            requires(const_value && !other_const)
        iterator_type(iterator_type<other_const> other) noexcept :
            current_(other.current_) {}

        reference operator*() const noexcept {
            return **current_;
        }

        pointer operator->() const noexcept {
            return current_->get();
        }

    private:
        inner_iterator_type current_{};
    };

public:
    using value_type = t_type;
    using iterator = iterator_type<false>;
    using const_iterator = iterator_type<true>;

    model_boxed_array() noexcept = default;

    model_boxed_array(const model_boxed_array&) = delete;
    model_boxed_array& operator=(const model_boxed_array&) = delete;

    model_boxed_array(model_boxed_array&& other) noexcept :
        items_(std::move(other.items_)) {
        other.items_.clear();
    }

    model_boxed_array& operator=(model_boxed_array&& other) noexcept(nothrow_move_assign) {
        if (this != &other) {
            detail::model_move_guard::reject_owned(other, this);
            std::vector<std::unique_ptr<t_type>> moved(std::move(other.items_));
            other.items_.clear();
            items_ = std::move(moved);
        }
        return *this;
    }

    ~model_boxed_array() = default;

    void reserve(std::size_t count) & {
        items_.reserve(count);
    }

    void resize(std::size_t count) &
        requires detail::safe_model_arguments<t_type>
    {
        const auto old_size = this->size();
        if (count < old_size) {
            items_.resize(count);
            return;
        }
        reserve(count);
        try {
            while (this->size() < count) {
                emplace_back();
            }
        } catch (...) {
            items_.resize(old_size);
            throw;
        }
    }

    template <typename... args_type>
        requires detail::safe_model_arguments<t_type, args_type&&...>
    t_type& emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        return emplace_parsed(detail::prepare_model_element<t_type>(*this, std::forward<args_type>(args)...));
    }

private:
    friend class detail::model_sequence_mixin<model_boxed_array<t_type>, t_type>;
    friend struct detail::model_value_factory;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(!detail::nothrow_model_move_leaf<t_type>)
    {
        for (const auto& item : items_) {
            if (detail::address_within_range(address, item.get(), sizeof(t_type)) || detail::model_move_guard::owns(*item, address)) {
                return true;
            }
        }
        return false;
    }

    template <typename input_type>
    t_type& emplace_parsed(input_type&& value) {
        if (this->size() == items_.capacity()) {
            if (this->size() == items_.max_size()) {
                throw std::length_error("model boxed array is too large");
            }
            const auto growth = (std::min)((std::max)(this->size(), std::size_t{1}), items_.max_size() - this->size());
            items_.reserve(this->size() + growth);
        }
        auto stored = std::make_unique<t_type>(std::forward<input_type>(value));
        auto& ref = *stored;
        items_.push_back(std::move(stored));
        return ref;
    }

    std::vector<std::unique_ptr<t_type>> items_;
};

class model_map_key final {
    template <typename>
    friend class model_map;

    std::string text_;

    explicit model_map_key(std::string_view key) :
        text_(key) {}
    explicit model_map_key(std::string&& key) noexcept :
        text_(std::move(key)) {}
    model_map_key(model_map_key&&) = default;
    model_map_key& operator=(model_map_key&&) = default;

public:
    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return text_;
    }
    std::string_view view() const&& = delete;
    [[nodiscard]] const char* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return text_.data();
    }
    const char* data() const&& = delete;
    [[nodiscard]] std::size_t size() const noexcept {
        return text_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return text_.empty();
    }
    [[nodiscard]] std::string clone() const {
        return text_;
    }
    operator const std::string&() const& noexcept RUVIA_LIFETIMEBOUND {
        return text_;
    }
    operator const std::string&() const&& = delete;
    operator std::string_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return text_;
    }
    operator std::string_view() const&& = delete;

    friend bool operator==(const model_map_key&, const model_map_key&) = default;
    friend bool operator==(const model_map_key& left, std::string_view right) noexcept {
        return left.text_ == right;
    }
    friend bool operator==(const model_map_key& left, const std::string& right) noexcept {
        return left.text_ == right;
    }
    friend bool operator==(const model_map_key& left, const char* right) noexcept {
        return right != nullptr && left.text_ == std::string_view(right);
    }
};

// Move-only insertion-ordered string-keyed map for dynamic JSON dictionaries
// (`map<string>`, `map<int64_t>`, `map<MyModel>`, etc.).
template <typename v_type>
class model_map final {
public:
    class entry_type;
    using entry_key = model_map_key;

    class entry_type {
        friend class model_map;

        template <typename key_type>
        entry_type(key_type&& key, v_type&& value) :
            key_(std::forward<key_type>(key)),
            value_(std::move(value)) {}
        entry_type(entry_type&&) = default;
        entry_type& operator=(entry_type&&) = default;

    public:
        entry_key key_;
        v_type value_;

        friend bool operator==(const entry_type& left, const entry_type& right) {
            return left.key_ == right.key_ && detail::model_values_equal(left.value_, right.value_);
        }
    };

private:
    // Only storage relocation may move a key. Iterators expose the base entry
    // by reference, so moving or assigning an entire entry cannot bypass the index.
    struct stored_entry final : entry_type {
        template <typename key_type>
        stored_entry(key_type&& key, v_type&& value) :
            entry_type(std::forward<key_type>(key), std::move(value)) {}
    };

    template <bool is_const>
    class entry_iterator final : public detail::model_iterator_operations<entry_iterator<is_const>> {
        friend class detail::model_iterator_operations<entry_iterator<is_const>>;
        using inner_iterator = std::conditional_t<is_const, typename std::vector<stored_entry>::const_iterator, typename std::vector<stored_entry>::iterator>;
        inner_iterator current_{};
        friend class model_map;
        template <bool>
        friend class entry_iterator;
        explicit entry_iterator(inner_iterator current) noexcept :
            current_(current) {}

    public:
        using value_type = entry_type;
        using pointer = std::conditional_t<is_const, const entry_type*, entry_type*>;
        using reference = std::conditional_t<is_const, const entry_type&, entry_type&>;

        entry_iterator() noexcept = default;
        template <bool other_const>
            requires(is_const && !other_const)
        entry_iterator(entry_iterator<other_const> other) noexcept :
            current_(other.current_) {}

        reference operator*() const noexcept {
            return *current_;
        }
        pointer operator->() const noexcept {
            return std::addressof(**this);
        }
    };

    static constexpr bool nothrow_move_assign = detail::nothrow_model_move_leaf<v_type>;

public:
    using mapped_type = v_type;
    using value_type = entry_type;
    using size_type = std::size_t;
    using iterator = entry_iterator<false>;
    using const_iterator = entry_iterator<true>;

    model_map() noexcept = default;
    model_map(const model_map&) = delete;
    model_map& operator=(const model_map&) = delete;

    model_map(model_map&& other) noexcept :
        entries_(std::move(other.entries_)),
        buckets_(std::move(other.buckets_)) {
        other.entries_.clear();
        other.buckets_.clear();
    }

    model_map& operator=(model_map&& other) noexcept(nothrow_move_assign) {
        if (this != &other) {
            detail::model_move_guard::reject_owned(other, this);
            auto moved_entries = std::move(other.entries_);
            auto moved_buckets = std::move(other.buckets_);
            other.entries_.clear();
            other.buckets_.clear();
            entries_ = std::move(moved_entries);
            buckets_ = std::move(moved_buckets);
        }
        return *this;
    }

    ~model_map() = default;

    [[nodiscard]] model_map clone() const {
        model_map copy;
        copy.entries_.reserve(size());
        for (const auto& entry : entries_) {
            copy.entries_.emplace_back(entry.key_.view(), detail::clone_model_value(entry.value_));
        }
        if (size() > small_map_limit) {
            // Entry order is identical. Rehash only to shed an oversized index.
            const auto count = detail::model_map_bucket_size(size());
            if (count == buckets_.size()) {
                copy.buckets_ = buckets_;
            } else {
                copy.rehash_to(count);
            }
        }
        return copy;
    }

    [[nodiscard]] bool empty() const noexcept {
        return entries_.empty();
    }

    [[nodiscard]] size_type size() const noexcept {
        return entries_.size();
    }

    void reserve(size_type count) & {
        ensure_bucket_capacity_for_insert(count);
        entries_.reserve(count);
    }

    void clear() & noexcept {
        entries_.clear();
        buckets_.clear();
    }

    [[nodiscard]] iterator begin() & noexcept RUVIA_LIFETIMEBOUND {
        return iterator(entries_.begin());
    }
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_iterator(entries_.begin());
    }
    iterator begin() const&& = delete;

    [[nodiscard]] iterator end() & noexcept RUVIA_LIFETIMEBOUND {
        return iterator(entries_.end());
    }
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_iterator(entries_.end());
    }
    iterator end() const&& = delete;

    [[nodiscard]] bool contains(std::string_view key) const noexcept {
        return locate_key(key).index_ != entries_.size();
    }

    [[nodiscard]] v_type* find(std::string_view key) & noexcept RUVIA_LIFETIMEBOUND {
        const auto index = locate_key(key).index_;
        return index < entries_.size() ? std::addressof(entries_[index].value_) : nullptr;
    }
    [[nodiscard]] const v_type* find(std::string_view key) const& noexcept RUVIA_LIFETIMEBOUND {
        const auto index = locate_key(key).index_;
        return index < entries_.size() ? std::addressof(entries_[index].value_) : nullptr;
    }
    const v_type* find(std::string_view) const&& = delete;

    [[nodiscard]] v_type& at(std::string_view key) & RUVIA_LIFETIMEBOUND {
        auto* found = find(key);
        if (found == nullptr) {
            throw std::out_of_range("ruvia::model_map key not found");
        }
        return *found;
    }
    [[nodiscard]] const v_type& at(std::string_view key) const& RUVIA_LIFETIMEBOUND {
        const auto* found = find(key);
        if (found == nullptr) {
            throw std::out_of_range("ruvia::model_map key not found");
        }
        return *found;
    }
    const v_type& at(std::string_view) const&& = delete;

    template <typename... args_type>
        requires detail::safe_model_arguments<v_type, args_type&&...>
    v_type& insert_or_assign(std::string_view key, args_type&&... args) & RUVIA_LIFETIMEBOUND {
        // mutable_json exposes this map directly through as_object(). Validate
        // before consuming the value, even when the caller bypasses set().
        if constexpr (std::same_as<v_type, mutable_json>) {
            if (!is_valid_utf8(key)) {
                throw std::invalid_argument("mutable_json object key must be valid UTF-8");
            }
        }
        const auto position = locate_key(key);
        if (position.index_ < entries_.size()) {
            auto prepared = detail::prepare_model_element<v_type>(*this, std::forward<args_type>(args)...);
            auto& existing = entries_[position.index_].value_;
            existing = std::move(prepared);
            return existing;
        }
        // Unlike parser input, this key may alias a value consumed by insertion.
        std::string owned_key(key);
        auto prepared = detail::prepare_model_element<v_type>(*this, std::forward<args_type>(args)...);
        return append_unique(std::move(owned_key), std::move(prepared), position);
    }

    bool erase(std::string_view key) & noexcept(std::is_nothrow_move_assignable_v<stored_entry>) {
        const auto position = locate_key(key);
        const auto index = position.index_;
        if (index == entries_.size()) {
            return false;
        }
        if constexpr (std::is_nothrow_move_assignable_v<stored_entry>) {
            entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(index));
        } else {
            // A throwing value assignment must not shift keys out of their buckets.
            for (size_type i = index + 1; i < entries_.size(); ++i) {
                entries_[i - 1].value_ = std::move(entries_[i].value_);
            }
            for (size_type i = index + 1; i < entries_.size(); ++i) {
                entries_[i - 1].key_ = std::move(entries_[i].key_);
            }
            entries_.pop_back();
        }
        if (entries_.size() <= small_map_limit) {
            buckets_.clear();
            return true;
        }
        if (index != entries_.size()) {
            for (auto& bucket : buckets_) {
                if (bucket != empty_bucket && bucket > index) {
                    --bucket;
                }
            }
        }
        // Close the hole only with entries whose probe crossed it. Distances
        // wrap at the same power-of-two boundary as lookups.
        const auto mask = buckets_.size() - 1;
        auto hole = position.slot_;
        for (auto slot = (hole + 1) & mask; buckets_[slot] != empty_bucket; slot = (slot + 1) & mask) {
            const auto home = home_slot(entries_[buckets_[slot]].key_.view());
            if (((hole - home) & mask) < ((slot - home) & mask)) {
                buckets_[hole] = buckets_[slot];
                hole = slot;
            }
        }
        buckets_[hole] = empty_bucket;
        return true;
    }

    friend bool operator==(const model_map& left, const model_map& right) {
        if (left.size() != right.size()) {
            return false;
        }
        if (left.empty()) {
            return true;
        }
        for (const auto& entry : left.entries_) {
            const auto* found = right.find(entry.key_.view());
            if (found == nullptr || !detail::model_values_equal(*found, entry.value_)) {
                return false;
            }
        }
        return true;
    }

private:
    friend struct detail::model_value_factory;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(!detail::nothrow_model_move_leaf<v_type>)
    {
        if (detail::address_within_range(address, entries_.data(), entries_.size() * sizeof(stored_entry))) {
            return true;
        }
        if constexpr (detail::model_move_guard::can_own<v_type>) {
            for (const auto& entry : entries_) {
                if (detail::model_move_guard::owns(entry.value_, address)) {
                    return true;
                }
            }
        }
        return false;
    }

    static constexpr size_type small_map_limit = 8;
    static constexpr std::uint32_t empty_bucket = (std::numeric_limits<std::uint32_t>::max)();

    // A miss identifies the insertion slot until the index grows.
    struct key_position final {
        size_type index_;
        size_type slot_{};
    };

    [[nodiscard]] size_type home_slot(std::string_view key) const noexcept {
        return static_cast<size_type>(detail::hash_map_key(key)) & (buckets_.size() - 1);
    }

    [[nodiscard]] size_type vacant_slot(std::string_view key) const noexcept {
        auto slot = home_slot(key);
        while (buckets_[slot] != empty_bucket) {
            slot = (slot + 1) & (buckets_.size() - 1);
        }
        return slot;
    }

    [[nodiscard]] key_position locate_key(std::string_view key) const noexcept {
        if (buckets_.empty()) {
            for (size_type i = 0; i < entries_.size(); ++i) {
                if (entries_[i].key_.view() == key) {
                    return {.index_ = i};
                }
            }
            return {.index_ = entries_.size()};
        }
        auto slot = home_slot(key);
        while (buckets_[slot] != empty_bucket) {
            const auto index = buckets_[slot];
            if (entries_[index].key_.view() == key) {
                return {.index_ = index, .slot_ = slot};
            }
            slot = (slot + 1) & (buckets_.size() - 1);
        }
        return {.index_ = entries_.size(), .slot_ = slot};
    }

    void rehash_to(size_type bucket_count) {
        if (bucket_count > buckets_.capacity()) {
            buckets_ = std::vector<std::uint32_t>(bucket_count, empty_bucket);
        } else {
            buckets_.clear();
            buckets_.resize(bucket_count, empty_bucket);
        }
        for (size_type i = 0; i < entries_.size(); ++i) {
            buckets_[vacant_slot(entries_[i].key_.view())] = static_cast<std::uint32_t>(i);
        }
    }

    void ensure_bucket_capacity_for_insert(size_type next_entry_count) {
        if (next_entry_count > empty_bucket) {
            throw std::length_error("ruvia::model_map is too large");
        }
        if (next_entry_count > small_map_limit && next_entry_count > (buckets_.size() / 4) * 3) {
            rehash_to(detail::model_map_bucket_size(next_entry_count));
        }
    }

    template <typename key_type, typename input_type>
    v_type& append_unique(key_type&& key, input_type&& value, key_position position) {
        const auto previous_count = buckets_.size();
        ensure_bucket_capacity_for_insert(position.index_ + 1);
        if (buckets_.size() != previous_count) {
            position.slot_ = vacant_slot(key);
        }
        entries_.emplace_back(std::forward<key_type>(key), std::forward<input_type>(value));
        if (!buckets_.empty()) {
            buckets_[position.slot_] = static_cast<std::uint32_t>(position.index_);
        }
        return entries_.back().value_;
    }

    std::vector<stored_entry> entries_;
    std::vector<std::uint32_t> buckets_;
};

}  // namespace ruvia
