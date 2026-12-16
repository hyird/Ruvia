#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <span>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/model_scalars.h"

// Owning move-only model containers: ruvia::model_array, ruvia::model_boxed_array,
// ruvia::model_map_key, and ruvia::model_map.

namespace ruvia {

template <typename t_type>
class model_array;
template <typename t_type>
class model_boxed_array;
template <typename v_type>
class model_map;

namespace detail {

struct model_value_factory;

[[nodiscard]] std::uint64_t hash_map_key(std::string_view key) noexcept;
[[nodiscard]] std::size_t model_map_bucket_size(std::size_t needed_entries);

template <typename value_type, typename... ancestors>
inline constexpr bool contains_borrowable_json<model_array<value_type>, ancestors...> = contains_borrowable_json<value_type, ancestors...>;
template <typename value_type, typename... ancestors>
inline constexpr bool contains_borrowable_json<model_boxed_array<value_type>, ancestors...> = contains_borrowable_json<value_type, ancestors...>;
template <typename value_type, typename... ancestors>
inline constexpr bool contains_borrowable_json<model_map<value_type>, ancestors...> = contains_borrowable_json<value_type, ancestors...>;

template <typename value_type>
inline constexpr bool model_field_value<model_array<value_type>> = model_field_value<std::remove_cvref_t<value_type>>;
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

}  // namespace detail

template <typename t_type>
class model_array final {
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

    [[nodiscard]] model_array clone() const {
        model_array copy;
        copy.reserve(size());
        for (const auto& value : items_) {
            copy.items_.emplace_back(detail::clone_model_value(value));
        }
        return copy;
    }

    [[nodiscard]] bool empty() const noexcept {
        return items_.empty();
    }

    [[nodiscard]] size_type size() const noexcept {
        return items_.size();
    }

    [[nodiscard]] size_type capacity() const noexcept {
        return items_.capacity();
    }

    [[nodiscard]] reference operator[](size_type index) & noexcept RUVIA_LIFETIMEBOUND {
        return items_[index];
    }
    [[nodiscard]] const_reference operator[](size_type index) const& noexcept RUVIA_LIFETIMEBOUND {
        return items_[index];
    }
    [[nodiscard]] const_reference operator[](size_type) const&& = delete;

    [[nodiscard]] reference front() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.front();
    }
    [[nodiscard]] const_reference front() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.front();
    }
    [[nodiscard]] const_reference front() const&& = delete;

    [[nodiscard]] reference back() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.back();
    }
    [[nodiscard]] const_reference back() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.back();
    }
    [[nodiscard]] const_reference back() const&& = delete;

    [[nodiscard]] iterator begin() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.begin();
    }
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.begin();
    }
    iterator begin() const&& = delete;

    [[nodiscard]] iterator end() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.end();
    }
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.end();
    }
    iterator end() const&& = delete;

    void reserve(size_type count) & {
        if (count > capacity()) {
            retain_before_relocation();
            items_.reserve(count);
        }
    }
    void reserve(size_type) && = delete;

    void clear() & noexcept {
        items_.clear();
    }
    void clear() && = delete;

    void resize(size_type count) & {
        if (count < size()) {
            truncate(count);
            return;
        }
        if (count > capacity()) {
            retain_before_relocation();
        }
        items_.resize(count);
    }
    void resize(size_type) && = delete;

    void resize(size_type count, const t_type& value) & {
        const auto old_size = size();
        if (count <= old_size) {
            if (count < old_size) {
                truncate(count);
            }
            return;
        }
        t_type stable = detail::clone_model_value(value);
        reserve(count);
        try {
            while (size() < count - 1) {
                items_.emplace_back(detail::clone_model_value(std::as_const(stable)));
            }
            items_.emplace_back(std::move(stable));
        } catch (...) {
            while (size() > old_size) {
                items_.pop_back();
            }
            throw;
        }
    }
    void resize(size_type, const t_type&) && = delete;

    [[nodiscard]] std::span<const t_type> items() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_;
    }
    std::span<const t_type> items() const&& = delete;

    template <std::same_as<std::vector<t_type>> vector_type>
    void assign(vector_type&& value) & noexcept(nothrow_move_assign) {
        detail::model_move_guard::prepare_replacement(value, *this);
        auto moved = std::exchange(value, {});
        items_ = std::move(moved);
    }
    template <std::same_as<std::vector<t_type>> vector_type>
    void assign(vector_type&&) && = delete;

    [[nodiscard]] std::vector<t_type> take_items() && noexcept {
        return std::exchange(items_, {});
    }
    std::vector<t_type> take_items() & = delete;

    template <typename... args_type>
    reference emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        auto prepared = detail::prepare_model_element<t_type>(*this, std::forward<args_type>(args)...);
        if (size() == capacity()) {
            retain_before_relocation();
        }
        return items_.emplace_back(std::move(prepared));
    }
    template <typename... args_type>
    reference emplace_back(args_type&&...) && = delete;

    void push_back(const t_type& value) & {
        (void)emplace_back(value);
    }
    void push_back(const t_type&) && = delete;

    void push_back(t_type&& value) & {
        (void)emplace_back(std::move(value));
    }
    void push_back(t_type&&) && = delete;

    friend bool operator==(const model_array& left, const model_array& right) {
        return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin());
    }

private:
    friend struct detail::model_value_factory;
    friend struct detail::model_move_guard;

    void truncate(size_type count) {
        detail::retain_model_prefix(*this, count);
        while (size() > count) {
            items_.pop_back();
        }
    }

    void retain_before_relocation() {
        // JSON leaf documents live outside the vector; a model's short text does not.
        if constexpr (!detail::model_move_leaf<t_type> && detail::contains_borrowable_json<t_type>) {
            detail::retain_model_text(*this);
        }
    }

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(!detail::nothrow_model_move_leaf<t_type>)
    {
        return detail::model_move_guard::owns(items_, address);
    }

    void emplace_parsed(t_type&& value) {
        items_.emplace_back(std::move(value));
    }

    std::vector<t_type> items_;
};

template <>
class model_array<bool> final {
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

    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }

    [[nodiscard]] size_type size() const noexcept {
        return size_;
    }

    [[nodiscard]] size_type capacity() const noexcept {
        return capacity_;
    }

    [[nodiscard]] reference operator[](size_type index) & noexcept RUVIA_LIFETIMEBOUND {
        return data_[index];
    }
    [[nodiscard]] const_reference operator[](size_type index) const& noexcept RUVIA_LIFETIMEBOUND {
        return data_[index];
    }
    const_reference operator[](size_type) const&& = delete;

    [[nodiscard]] reference front() & noexcept RUVIA_LIFETIMEBOUND {
        return data_[0];
    }
    [[nodiscard]] const_reference front() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_[0];
    }
    const_reference front() const&& = delete;

    [[nodiscard]] reference back() & noexcept RUVIA_LIFETIMEBOUND {
        return data_[size_ - 1];
    }
    [[nodiscard]] const_reference back() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_[size_ - 1];
    }
    const_reference back() const&& = delete;

    [[nodiscard]] iterator begin() & noexcept RUVIA_LIFETIMEBOUND {
        return data_.get();
    }
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_.get();
    }
    iterator begin() const&& = delete;

    [[nodiscard]] iterator end() & noexcept RUVIA_LIFETIMEBOUND {
        return data_.get() + size_;
    }
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_.get() + size_;
    }
    iterator end() const&& = delete;

    void reserve(size_type count) &;
    void reserve(size_type) && = delete;

    void clear() & noexcept {
        size_ = 0;
    }
    void clear() && = delete;

    void resize(size_type count) &;
    void resize(size_type) && = delete;

    void resize(size_type count, bool value) &;
    void resize(size_type, bool) && = delete;

    [[nodiscard]] std::span<const bool> items() const& noexcept RUVIA_LIFETIMEBOUND {
        return {data_.get(), size_};
    }
    std::span<const bool> items() const&& = delete;

    template <std::same_as<std::vector<bool>> vector_type>
    void assign(vector_type&& value) & {
        assign_vector(value);
    }
    template <std::same_as<std::vector<bool>> vector_type>
    void assign(vector_type&&) && = delete;

    [[nodiscard]] std::vector<bool> take_items() &&;
    std::vector<bool> take_items() & = delete;

    template <typename... args_type>
    reference emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const bool prepared = detail::make_model_value<bool>(std::forward<args_type>(args)...);
        grow_for_append();
        data_[size_] = prepared;
        return data_[size_++];
    }
    template <typename... args_type>
    reference emplace_back(args_type&&...) && = delete;

    template <std::same_as<bool> bool_type>
    void push_back(bool_type value) & {
        (void)emplace_back(value);
    }
    template <std::same_as<bool> bool_type>
    void push_back(bool_type) && = delete;

    friend bool operator==(const model_array& left, const model_array& right) noexcept {
        return left.equals(right);
    }

private:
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

}  // namespace detail

template <typename t_type>
class model_boxed_array final {
    static constexpr bool nothrow_move_assign = detail::nothrow_model_move_leaf<t_type>;

    template <bool const_value>
    class iterator_type final {
    public:
        using inner_iterator_type = std::conditional_t<const_value, typename std::vector<std::unique_ptr<t_type>>::const_iterator, typename std::vector<std::unique_ptr<t_type>>::iterator>;
        using difference_type = typename inner_iterator_type::difference_type;
        using value_type = t_type;
        using reference = std::conditional_t<const_value, const t_type&, t_type&>;
        using pointer = std::conditional_t<const_value, const t_type*, t_type*>;
        using iterator_category = std::forward_iterator_tag;

        iterator_type() noexcept = default;

        explicit iterator_type(inner_iterator_type current) noexcept :
            current_(current) {}

        reference operator*() const noexcept {
            return **current_;
        }

        pointer operator->() const noexcept {
            return current_->get();
        }

        iterator_type& operator++() noexcept {
            ++current_;
            return *this;
        }

        iterator_type operator++(int) noexcept {
            auto copy = *this;
            ++current_;
            return copy;
        }

        friend bool operator==(const iterator_type& left, const iterator_type& right) noexcept {
            return left.current_ == right.current_;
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
            detail::model_move_guard::prepare_replacement(other, *this);
            std::vector<std::unique_ptr<t_type>> moved(std::move(other.items_));
            other.items_.clear();
            items_ = std::move(moved);
        }
        return *this;
    }

    ~model_boxed_array() = default;

    [[nodiscard]] model_boxed_array clone() const {
        model_boxed_array copy;
        copy.reserve(size());
        for (const auto& value : *this) {
            copy.emplace_parsed(detail::clone_model_value(value));
        }
        return copy;
    }

    [[nodiscard]] bool empty() const noexcept {
        return items_.empty();
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return items_.size();
    }

    [[nodiscard]] const t_type& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return *items_[index];
    }
    [[nodiscard]] t_type& operator[](std::size_t index) & noexcept RUVIA_LIFETIMEBOUND {
        return *items_[index];
    }
    [[nodiscard]] const t_type& operator[](std::size_t) const&& = delete;

    [[nodiscard]] const t_type& front() const& noexcept RUVIA_LIFETIMEBOUND {
        return *items_.front();
    }
    [[nodiscard]] t_type& front() & noexcept RUVIA_LIFETIMEBOUND {
        return *items_.front();
    }
    [[nodiscard]] const t_type& front() const&& = delete;

    [[nodiscard]] const t_type& back() const& noexcept RUVIA_LIFETIMEBOUND {
        return *items_.back();
    }
    [[nodiscard]] t_type& back() & noexcept RUVIA_LIFETIMEBOUND {
        return *items_.back();
    }
    [[nodiscard]] const t_type& back() const&& = delete;

    [[nodiscard]] iterator begin() & noexcept RUVIA_LIFETIMEBOUND {
        return iterator(items_.begin());
    }
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_iterator(items_.begin());
    }
    void begin() const&& = delete;

    [[nodiscard]] iterator end() & noexcept RUVIA_LIFETIMEBOUND {
        return iterator(items_.end());
    }
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_iterator(items_.end());
    }
    void end() const&& = delete;

    void clear() & noexcept {
        items_.clear();
    }
    void clear() && = delete;

    void reserve(std::size_t count) & {
        items_.reserve(count);
    }
    void reserve(std::size_t) && = delete;

    void resize(std::size_t count) & {
        const auto old_size = size();
        if (count < old_size) {
            detail::retain_model_prefix(*this, count);
            items_.resize(count);
            return;
        }
        reserve(count);
        try {
            while (size() < count) {
                emplace_back();
            }
        } catch (...) {
            items_.resize(old_size);
            throw;
        }
    }
    void resize(std::size_t) && = delete;

    template <typename... args_type>
    t_type& emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        return emplace_parsed(detail::prepare_model_element<t_type>(*this, std::forward<args_type>(args)...));
    }
    template <typename... args_type>
    t_type& emplace_back(args_type&&...) && = delete;

    void push_back(const t_type& value) & {
        (void)emplace_back(value);
    }
    void push_back(const t_type&) && = delete;

    void push_back(t_type&& value) & {
        (void)emplace_back(std::move(value));
    }
    void push_back(t_type&&) && = delete;

    friend bool operator==(const model_boxed_array& left, const model_boxed_array& right) {
        if (left.size() != right.size()) {
            return false;
        }
        for (std::size_t i = 0; i < left.size(); ++i) {
            if (!(left[i] == right[i])) {
                return false;
            }
        }
        return true;
    }

private:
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
        if (size() == items_.capacity()) {
            if (size() == items_.max_size()) {
                throw std::length_error("model boxed array is too large");
            }
            const auto growth = (std::min)((std::max)(size(), std::size_t{1}), items_.max_size() - size());
            items_.reserve(size() + growth);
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

    model_string text_;

    explicit model_map_key(std::string_view key) :
        text_(key) {}
    explicit model_map_key(model_string&& key) noexcept :
        text_(std::move(key)) {}
    model_map_key(model_map_key&&) = default;
    model_map_key& operator=(model_map_key&&) = default;

public:
    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return text_.view();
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
    [[nodiscard]] model_string clone() const {
        return text_.clone();
    }
    operator const model_string&() const& noexcept RUVIA_LIFETIMEBOUND {
        return text_;
    }
    operator const model_string&() const&& = delete;
    operator std::string_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return text_.view();
    }
    operator std::string_view() const&& = delete;

    friend bool operator==(const model_map_key&, const model_map_key&) = default;
    friend bool operator==(const model_map_key& left, std::string_view right) noexcept {
        return left.text_ == right;
    }
    template <std::same_as<model_string> text_type>
    friend bool operator==(const model_map_key& left, const text_type& right) noexcept {
        return left.text_ == right;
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
            return left.key_ == right.key_ && left.value_ == right.value_;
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
    class entry_iterator final {
        using inner_iterator = std::conditional_t<is_const, typename std::vector<stored_entry>::const_iterator, typename std::vector<stored_entry>::iterator>;
        inner_iterator current_{};
        friend class model_map;
        template <bool>
        friend class entry_iterator;
        explicit entry_iterator(inner_iterator current) noexcept :
            current_(current) {}

    public:
        using difference_type = std::ptrdiff_t;
        using value_type = entry_type;
        using pointer = std::conditional_t<is_const, const entry_type*, entry_type*>;
        using reference = std::conditional_t<is_const, const entry_type&, entry_type&>;
        using iterator_category = std::random_access_iterator_tag;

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
        reference operator[](difference_type n) const noexcept {
            return current_[n];
        }
        entry_iterator& operator++() noexcept {
            ++current_;
            return *this;
        }
        entry_iterator& operator--() noexcept {
            --current_;
            return *this;
        }
        entry_iterator operator++(int) noexcept {
            auto old = *this;
            ++*this;
            return old;
        }
        entry_iterator operator--(int) noexcept {
            auto old = *this;
            --*this;
            return old;
        }
        entry_iterator& operator+=(difference_type n) noexcept {
            current_ += n;
            return *this;
        }
        entry_iterator& operator-=(difference_type n) noexcept {
            current_ -= n;
            return *this;
        }
        friend entry_iterator operator+(entry_iterator it, difference_type n) noexcept {
            return it += n;
        }
        friend entry_iterator operator+(difference_type n, entry_iterator it) noexcept {
            return it += n;
        }
        friend entry_iterator operator-(entry_iterator it, difference_type n) noexcept {
            return it -= n;
        }
        friend difference_type operator-(entry_iterator a, entry_iterator b) noexcept {
            return a.current_ - b.current_;
        }
        friend auto operator<=>(const entry_iterator&, const entry_iterator&) = default;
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
            detail::model_move_guard::prepare_replacement(other, *this);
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
        if (count > entries_.capacity()) {
            detail::retain_model_text(*this);
            entries_.reserve(count);
        }
    }
    void reserve(size_type) && = delete;

    void clear() & noexcept {
        entries_.clear();
        buckets_.clear();
    }
    void clear() && = delete;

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
    v_type& insert_or_assign(std::string_view key, args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const auto position = locate_key(key);
        if (position.index_ < entries_.size()) {
            auto prepared = detail::prepare_model_element<v_type>(*this, std::forward<args_type>(args)...);
            auto& existing = entries_[position.index_].value_;
            retain_survivors(existing);
            existing = std::move(prepared);
            return existing;
        }
        // Unlike parser input, this key may alias a value consumed by insertion.
        model_string owned_key(key);
        auto prepared = detail::prepare_model_element<v_type>(*this, std::forward<args_type>(args)...);
        if (entries_.size() == entries_.capacity()) {
            detail::retain_model_text(*this);
        }
        return append_unique(std::move(owned_key), std::move(prepared), position);
    }
    template <typename... args_type>
    v_type& insert_or_assign(std::string_view, args_type&&...) && = delete;

    bool erase(std::string_view key) & noexcept(std::is_nothrow_move_assignable_v<stored_entry>) {
        const auto position = locate_key(key);
        const auto index = position.index_;
        if (index == entries_.size()) {
            return false;
        }
        retain_survivors(entries_[index].value_);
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
    bool erase(std::string_view) && = delete;

    friend bool operator==(const model_map& left, const model_map& right) {
        if (left.size() != right.size()) {
            return false;
        }
        if (left.empty()) {
            return true;
        }
        for (const auto& entry : left.entries_) {
            const auto* found = right.find(entry.key_.view());
            if (found == nullptr || !(*found == entry.value_)) {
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

    // Even an earlier entry can borrow a later key, value or decoded JSON name.
    void retain_survivors(const v_type& removed) {
        if constexpr (detail::contains_borrowable_json<v_type>) {
            detail::model_text_retention<model_map>::own(*this, removed);
        }
    }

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

namespace detail {

struct model_value_factory final {
    template <typename target_type>
    static void emplace_parsed(target_type& target, typename target_type::value_type&& value) {
        target.emplace_parsed(std::move(value));
    }

    template <typename v_type>
    [[nodiscard]] static auto prepare_map_key(const model_map<v_type>& target, std::string_view key) noexcept {
        return target.locate_key(key);
    }

    template <typename v_type>
    static void emplace_parsed_map_new(model_map<v_type>& target, std::string_view key, v_type&& value, typename model_map<v_type>::key_position position) {
        target.append_unique(key, std::move(value), position);
    }
};

template <typename t_type>
struct model_collection_parse_access<model_array<t_type>> final {
    static void emplace_parsed(model_array<t_type>& target, t_type&& value) {
        model_value_factory::emplace_parsed(target, std::move(value));
    }
};

template <typename t_type>
struct model_collection_parse_access<model_boxed_array<t_type>> final {
    static void emplace_parsed(model_boxed_array<t_type>& target, t_type&& value) {
        model_value_factory::emplace_parsed(target, std::move(value));
    }
};

template <typename v_type>
struct model_collection_parse_access<model_map<v_type>> final {
    [[nodiscard]] static auto prepare_map_key(const model_map<v_type>& target, std::string_view key) noexcept {
        return model_value_factory::prepare_map_key(target, key);
    }

    template <typename position_type>
    static void emplace_parsed_map_new(model_map<v_type>& target, std::string_view key, v_type&& value, position_type position) {
        model_value_factory::emplace_parsed_map_new(target, key, std::move(value), position);
    }
};

}  // namespace detail
}  // namespace ruvia
