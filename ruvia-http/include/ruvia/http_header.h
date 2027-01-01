#pragma once

#include <compare>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"

namespace ruvia {

namespace detail {
struct http_header_access;
struct http_header_block_access;
}  // namespace detail

class http_header_view final {
public:
    constexpr http_header_view() noexcept = default;

    constexpr http_header_view(borrowed_text name, borrowed_text value) noexcept :
        name_(name.view()),
        value_(value.view()) {}

    [[nodiscard]] constexpr std::string_view name() const noexcept {
        return name_;
    }

    [[nodiscard]] constexpr std::string_view value() const noexcept {
        return value_;
    }

    [[nodiscard]] static constexpr http_header_view forward(borrowed_text name, borrowed_text value) noexcept {
        http_header_view field(name, value);
        field.forwarded_ = true;
        return field;
    }

    [[nodiscard]] constexpr bool forwarded() const noexcept {
        return forwarded_;
    }

    // Provenance affects validation, not field value equality.
    friend constexpr bool operator==(const http_header_view& left, const http_header_view& right) noexcept {
        return left.name_ == right.name_ && left.value_ == right.value_;
    }

private:
    std::string_view name_;
    std::string_view value_;
    bool forwarded_{false};
};

// An owned field returned by protocol parsers and events. The same value type
// represents initial fields and trailers for requests and responses.
class http_header final {
public:
    http_header(std::string_view name, std::string_view value) :
        http_header(name, value, name_case::preserve) {}

    explicit http_header(http_header_view field) :
        http_header(field.name(), field.value()) {
        forwarded_ = field.forwarded();
    }

    [[nodiscard]] static http_header forward(std::string_view name, std::string_view value) {
        return http_header(http_header_view::forward(name, value));
    }

    [[nodiscard]] bool forwarded() const noexcept {
        return forwarded_;
    }

    http_header(const http_header& other) :
        bytes_(!other.owned_ ? other.bytes_ : nullptr),
        name_size_(other.name_size_),
        value_size_(other.value_size_),
        owned_(other.owned_),
        forwarded_(other.forwarded_) {
        if (owned_) {
            const auto size = name_size_ + value_size_;
            if (size != 0) {
                auto owned = std::make_unique_for_overwrite<char[]>(size);
                std::memcpy(owned.get(), other.bytes_, size);
                bytes_ = owned.release();
            }
        }
    }

    http_header(http_header&& other) noexcept :
        bytes_(std::exchange(other.bytes_, nullptr)),
        name_size_(std::exchange(other.name_size_, 0)),
        value_size_(std::exchange(other.value_size_, 0)),
        owned_(std::exchange(other.owned_, false)),
        forwarded_(std::exchange(other.forwarded_, false)) {}

    http_header& operator=(const http_header& other) {
        if (this != &other) {
            http_header replacement(other);
            swap_storage(replacement);
        }
        return *this;
    }

    http_header& operator=(http_header&& other) noexcept {
        if (this != &other) {
            http_header replacement(std::move(other));
            swap_storage(replacement);
        }
        return *this;
    }

    ~http_header() noexcept {
        release();
    }

    // Owning boundaries that normalize field names lower-case them while
    // copying, so the field still costs one allocation.
    [[nodiscard]] static http_header with_lowercase_name(std::string_view name, std::string_view value) {
        return http_header(name, value, name_case::lowercase);
    }

    [[nodiscard]] std::string_view name() const& noexcept RUVIA_LIFETIMEBOUND {
        return name_size_ != 0 ? std::string_view(bytes_, name_size_) : std::string_view{};
    }
    std::string_view name() const&& = delete;
    [[nodiscard]] std::string_view value() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_size_ != 0 ? std::string_view(bytes_ + name_size_, value_size_) : std::string_view{};
    }
    std::string_view value() const&& = delete;

    [[nodiscard]] http_header_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return forwarded_ ? http_header_view::forward(name(), value()) : http_header_view(name(), value());
    }
    http_header_view view() const&& = delete;

    [[nodiscard]] operator http_header_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return view();
    }
    operator http_header_view() const&& = delete;

    friend bool operator==(const http_header& left, const http_header& right) noexcept {
        return left.name() == right.name() && left.value() == right.value();
    }

private:
    friend struct detail::http_header_access;

    constexpr http_header() noexcept = default;

    constexpr http_header(const char* static_bytes, std::size_t name_size, std::size_t value_size) noexcept :
        bytes_(static_bytes),
        name_size_(name_size),
        value_size_(value_size),
        owned_(false) {}

    enum class name_case : std::uint8_t { preserve,
        lowercase };

    http_header(std::string_view name, std::string_view value, name_case casing) :
        http_header(name, value.size(), casing, [value](char* output) noexcept {
            std::memcpy(output, value.data(), value.size());
        }) {}

    template <typename fill_type>
    http_header(std::string_view name, std::size_t value_size, name_case casing, fill_type fill) :
        name_size_(name.size()),
        value_size_(value_size),
        owned_(true) {
        if (value_size_ > (std::numeric_limits<std::size_t>::max)() - name_size_) {
            throw std::length_error("HTTP header storage size overflows size_t");
        }
        const auto size = name_size_ + value_size_;
        if (size != 0) {
            auto owned = std::make_unique_for_overwrite<char[]>(size);
            if (casing == name_case::lowercase) {
                for (std::size_t index = 0; index < name_size_; ++index) {
                    owned[index] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(name[index])));
                }
            } else if (!name.empty()) {
                std::memcpy(owned.get(), name.data(), name_size_);
            }
            if (value_size_ != 0) {
                fill(owned.get() + name_size_);
            }
            bytes_ = owned.release();
        }
    }

    void release() noexcept {
        auto* const bytes = std::exchange(bytes_, nullptr);
        name_size_ = 0;
        value_size_ = 0;
        if (std::exchange(owned_, false) && bytes != nullptr) {
            const std::unique_ptr<const char[]> retired(bytes);
        }
    }

    void swap_storage(http_header& other) noexcept {
        std::swap(bytes_, other.bytes_);
        std::swap(name_size_, other.name_size_);
        std::swap(value_size_, other.value_size_);
        std::swap(owned_, other.owned_);
        std::swap(forwarded_, other.forwarded_);
    }

    const char* bytes_{nullptr};
    std::size_t name_size_{};
    std::size_t value_size_{};
    bool owned_{false};
    bool forwarded_{false};
};

// Zero-copy HTTP header-view span held by a request, response, handshake, or
// client option struct. Like borrowed_text, it accepts borrowed spans and
// contiguous owning-container lvalues while rejecting temporary owning
// containers (std::vector, std::array) and initializer_list
// values whose backing storage would expire before the struct is consumed.
using borrowed_http_headers = borrowed_span<http_header_view>;

static_assert(sizeof(borrowed_http_headers) == sizeof(std::span<const http_header_view>));

using http_unique_field_lookup = unique_lookup<std::string_view>;

// Contiguous single-arena owner for decoded HTTP field lines (response heads,
// trailers, and push promises). Avoids per-field string heap allocations while
// exposing value-returning http_header_view iteration and lookups.
class http_header_block final {
public:
    using value_type = http_header_view;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;

    class const_iterator final {
    public:
        using iterator_concept = std::random_access_iterator_tag;
        using iterator_category = std::input_iterator_tag;
        using value_type = http_header_view;
        using difference_type = std::ptrdiff_t;

        struct arrow_proxy final {
            http_header_view value_;

            [[nodiscard]] constexpr const http_header_view* operator->() const noexcept {
                return &value_;
            }
        };

        constexpr const_iterator() noexcept = default;

        [[nodiscard]] http_header_view operator*() const noexcept;
        [[nodiscard]] arrow_proxy operator->() const noexcept {
            return {**this};
        }
        [[nodiscard]] http_header_view operator[](difference_type offset) const noexcept;

        constexpr const_iterator& operator++() noexcept {
            ++index_;
            return *this;
        }
        constexpr const_iterator operator++(int) noexcept {
            auto copy = *this;
            ++index_;
            return copy;
        }
        constexpr const_iterator& operator--() noexcept {
            --index_;
            return *this;
        }
        constexpr const_iterator operator--(int) noexcept {
            auto copy = *this;
            --index_;
            return copy;
        }
        constexpr const_iterator& operator+=(difference_type offset) noexcept {
            index_ = static_cast<std::size_t>(static_cast<difference_type>(index_) + offset);
            return *this;
        }
        constexpr const_iterator& operator-=(difference_type offset) noexcept {
            index_ = static_cast<std::size_t>(static_cast<difference_type>(index_) - offset);
            return *this;
        }
        [[nodiscard]] friend constexpr const_iterator operator+(const_iterator cursor, difference_type offset) noexcept {
            cursor += offset;
            return cursor;
        }
        [[nodiscard]] friend constexpr const_iterator operator+(difference_type offset, const_iterator cursor) noexcept {
            cursor += offset;
            return cursor;
        }
        [[nodiscard]] friend constexpr const_iterator operator-(const_iterator cursor, difference_type offset) noexcept {
            cursor -= offset;
            return cursor;
        }
        [[nodiscard]] friend constexpr difference_type operator-(const const_iterator& left, const const_iterator& right) noexcept {
            return static_cast<difference_type>(left.index_) - static_cast<difference_type>(right.index_);
        }
        [[nodiscard]] constexpr bool operator==(const const_iterator&) const noexcept = default;
        [[nodiscard]] constexpr auto operator<=>(const const_iterator&) const noexcept = default;

    private:
        friend class http_header_block;
        constexpr const_iterator(const http_header_block* owner, std::size_t index) noexcept :
            owner_(owner),
            index_(index) {}

        const http_header_block* owner_{nullptr};
        std::size_t index_{0};
    };

    http_header_block() noexcept = default;

    [[nodiscard]] std::size_t size() const noexcept {
        return entries_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return entries_.empty();
    }
    [[nodiscard]] std::size_t storage_bytes() const noexcept {
        return storage_.size();
    }
    [[nodiscard]] std::size_t heap_bytes() const noexcept {
        static const auto inline_capacity = std::string{}.capacity();
        const auto bytes = storage_.capacity() > inline_capacity ? storage_.capacity() : 0;
        const auto entries = entries_.capacity() * sizeof(field_ends);
        return bytes > (std::numeric_limits<std::size_t>::max)() - entries ? (std::numeric_limits<std::size_t>::max)() : bytes + entries;
    }
    // Compact both the field directory and its byte store without reallocating.
    template <typename predicate>
        requires std::is_nothrow_invocable_r_v<bool, predicate&, http_header_view>
    void erase_if(predicate remove) noexcept {
        erase_if_from(0, remove);
    }

private:
    template <typename predicate>
    void erase_if_from(std::size_t first, predicate&& remove) noexcept {
        std::size_t start = first == 0 ? 0 : entries_[first - 1].value_end_;
        std::size_t kept = first, removed = 0, run = start;
        // Move each uninterrupted run of retained fields just once.
        const auto compact_run = [&]() noexcept {
            if (removed != 0 && run != start) {
                std::memmove(storage_.data() + (run - removed), storage_.data() + run, start - run);
            }
        };
        for (std::size_t i = first; i < size(); ++i) {
            const auto ends = entries_[i];
            if (remove(field_view(start, ends))) {
                compact_run();
                removed += ends.value_end_ - start;
                run = ends.value_end_;
            } else {
                if (kept != i) {
                    entries_[kept] = {ends.name_end_ - removed, ends.value_end_ - removed, ends.forwarded_};
                }
                ++kept;
            }
            start = ends.value_end_;
        }
        if (kept != size()) {
            compact_run();
            entries_.resize(kept);
            storage_.resize(start - removed);
        }
    }

public:
    [[nodiscard]] std::string_view storage_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return storage_;
    }
    std::string_view storage_view() const&& = delete;

    [[nodiscard]] http_header_view operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return field_view(index == 0 ? 0 : entries_[index - 1].value_end_, entries_[index]);
    }
    http_header_view operator[](std::size_t) const&& = delete;

    [[nodiscard]] http_header_view front() const& noexcept RUVIA_LIFETIMEBOUND {
        return (*this)[0];
    }
    http_header_view front() const&& = delete;

    [[nodiscard]] http_header_view back() const& noexcept RUVIA_LIFETIMEBOUND {
        return (*this)[entries_.size() - 1];
    }
    http_header_view back() const&& = delete;

    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return {this, 0};
    }
    const_iterator begin() const&& = delete;

    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return {this, entries_.size()};
    }
    const_iterator end() const&& = delete;

    [[nodiscard]] const_iterator cbegin() const& noexcept RUVIA_LIFETIMEBOUND {
        return begin();
    }
    const_iterator cbegin() const&& = delete;

    [[nodiscard]] const_iterator cend() const& noexcept RUVIA_LIFETIMEBOUND {
        return end();
    }
    const_iterator cend() const&& = delete;

    [[nodiscard]] std::optional<std::string_view> find(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    std::optional<std::string_view> find(std::string_view) const&& = delete;
    [[nodiscard]] http_unique_field_lookup find_unique(std::string_view name) const& noexcept RUVIA_LIFETIMEBOUND;
    http_unique_field_lookup find_unique(std::string_view) const&& = delete;

    void reserve(std::size_t entry_count);
    void reserve(std::size_t entry_count, std::size_t storage_bytes_capacity);
    void clear() noexcept {
        entries_.clear();
        storage_.clear();
    }

    // Explicit text creates a generated line; copying a view preserves its origin.
    void append(std::string_view name, std::string_view value);
    void append(http_header_view field);
    void forward(std::string_view name, std::string_view value);
    // Replace all case-insensitive matches at the first match, or append if absent.
    void set(std::string_view name, std::string_view value);
    void erase(std::string_view name);
    // Replace just one line with a generated field; throws out_of_range for a missing index.
    void replace_at(std::size_t index, std::string_view name, std::string_view value);
    void append_lowercase(std::string_view name, std::string_view value);
    friend bool operator==(const http_header_block& left, const http_header_block& right) noexcept;

private:
    friend struct detail::http_header_block_access;

    // Text is packed without gaps: the previous value ends where this name begins.
    struct field_ends final {
        std::size_t name_end_;
        std::size_t value_end_;
        bool forwarded_{false};

        bool operator==(const field_ends& other) const noexcept {
            return name_end_ == other.name_end_ && value_end_ == other.value_end_;
        }
    };

    [[nodiscard]] http_header_view field_view(std::size_t start, field_ends ends) const noexcept {
        const std::string_view name(storage_.data() + start, ends.name_end_ - start);
        const std::string_view value(storage_.data() + ends.name_end_, ends.value_end_ - ends.name_end_);
        return ends.forwarded_ ? http_header_view::forward(name, value) : http_header_view(name, value);
    }

    std::string storage_;
    std::vector<field_ends> entries_;
};

using response_headers = http_header_block;

inline http_header_view http_header_block::const_iterator::operator*() const noexcept {
    return (*owner_)[index_];
}

inline http_header_view http_header_block::const_iterator::operator[](difference_type offset) const noexcept {
    return (*owner_)[static_cast<std::size_t>(static_cast<difference_type>(index_) + offset)];
}

}  // namespace ruvia
