#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

#include "ruvia/byte_view.h"

namespace ruvia::detail {

// A C-string entry point is kept for literal-friendly APIs, but nullptr must
// not reach std::string_view(const char*)'s traits::length call. Normalizing it
// to the same empty view as the default wrapper keeps these noexcept borrowed
// values defined; consuming validators still decide whether empty is valid.
[[nodiscard]] constexpr std::string_view http_borrowed_c_string_view(const char* value) noexcept {
    return value == nullptr ? std::string_view{} : std::string_view(value);
}

// std::span<const element_type> parameters bind every contiguous range,
// including temporary std::string, std::vector, and std::array values. Reuse
// byte_view.h's shared predicate on deleted overloads of span entry points
// whose results borrow the input; borrowed ranges and lvalues still bind.

// Zero-copy protocol values frequently retain views into caller-owned character
// storage. Use this shared predicate on deleted overloads so a temporary owning
// char container (std::string, std::vector<char>, std::array<char, N>) cannot
// silently satisfy a std::string_view parameter and leave the returned view dangling.
template <typename range_type>
concept http_temporary_owning_char_string = temporary_owning_contiguous_range<range_type, char>;

[[nodiscard]] inline bool ascii_word_equals_ignore_case(std::uint64_t a, std::uint64_t b) noexcept {
    const std::uint64_t diff = a ^ b;
    if (diff == 0) {
        return true;
    }
    if ((diff & ~0x2020202020202020ULL) != 0) {
        return false;
    }
    const std::uint64_t mask = diff << 2;
    if ((a & mask) != 0) {
        return false;
    }
    const std::uint64_t clean = (a | 0x2020202020202020ULL) & 0x7f7f7f7f7f7f7f7fULL;
    const std::uint64_t is_alpha = (clean + 0x1f1f1f1f1f1f1f1fULL) & ~(clean + 0x0505050505050505ULL);
    return (is_alpha & mask) == mask;
}

}  // namespace ruvia::detail

namespace ruvia {

[[nodiscard]] constexpr unsigned char http_ascii_to_lower(unsigned char c) noexcept {
    return c >= 'A' && c <= 'Z' ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

[[nodiscard]] constexpr bool http_ascii_equals_ignore_case(std::string_view left, std::string_view right) noexcept {
    if (left.size() != right.size()) {
        return false;
    }
    if (!std::is_constant_evaluated()) {
        const std::size_t size = left.size();
        if (size >= 8) {
            std::size_t i = 0;
            for (; i + 8 <= size; i += 8) {
                std::uint64_t a = 0;
                std::uint64_t b = 0;
                std::memcpy(&a, left.data() + i, 8);
                std::memcpy(&b, right.data() + i, 8);
                if (!detail::ascii_word_equals_ignore_case(a, b)) {
                    return false;
                }
            }
            if (i < size) {
                std::uint64_t a = 0;
                std::uint64_t b = 0;
                std::memcpy(&a, left.data() + size - 8, 8);
                std::memcpy(&b, right.data() + size - 8, 8);
                return detail::ascii_word_equals_ignore_case(a, b);
            }
            return true;
        }
        if (size >= 4) {
            std::uint32_t a0 = 0;
            std::uint32_t b0 = 0;
            std::uint32_t a1 = 0;
            std::uint32_t b1 = 0;
            std::memcpy(&a0, left.data(), 4);
            std::memcpy(&b0, right.data(), 4);
            std::memcpy(&a1, left.data() + size - 4, 4);
            std::memcpy(&b1, right.data() + size - 4, 4);
            const std::uint64_t a = (static_cast<std::uint64_t>(a1) << 32) | a0;
            const std::uint64_t b = (static_cast<std::uint64_t>(b1) << 32) | b0;
            return detail::ascii_word_equals_ignore_case(a, b);
        }
    }
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (http_ascii_to_lower(static_cast<unsigned char>(left[i])) != http_ascii_to_lower(static_cast<unsigned char>(right[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] constexpr bool http_ascii_starts_with_ignore_case(std::string_view text, std::string_view prefix) noexcept {
    return text.size() >= prefix.size() && http_ascii_equals_ignore_case(text.substr(0, prefix.size()), prefix);
}

[[nodiscard]] constexpr bool http_ascii_ends_with_ignore_case(std::string_view text, std::string_view suffix) noexcept {
    return text.size() >= suffix.size() && http_ascii_equals_ignore_case(text.substr(text.size() - suffix.size()), suffix);
}

namespace detail {
inline void http_ascii_lowercase_in_place(char* out, std::size_t size) noexcept {
    std::size_t i = 0;
    for (; i + 8 <= size; i += 8) {
        std::uint64_t w = 0;
        std::memcpy(&w, out + i, 8);
        const std::uint64_t clean = w & 0x7f7f7f7f7f7f7f7fULL;
        const std::uint64_t upper_high = ~w & (clean + 0x3f3f3f3f3f3f3f3fULL) & ~(clean + 0x2525252525252525ULL) & 0x8080808080808080ULL;
        if (upper_high != 0) {
            w |= (upper_high >> 2);
            std::memcpy(out + i, &w, 8);
        }
    }
    for (; i < size; ++i) {
        out[i] = static_cast<char>(http_ascii_to_lower(static_cast<unsigned char>(out[i])));
    }
}
}  // namespace detail

// Owning copy of `text` with ASCII letters lowercased; other bytes are kept.
[[nodiscard]] inline std::string http_ascii_lowercase(std::string_view text) {
    std::string result(text);
    detail::http_ascii_lowercase_in_place(result.data(), result.size());
    return result;
}

// Text in static storage, checked at compile time.
class static_text final {
public:
    constexpr static_text() noexcept = default;

    // Keeps embedded NUL bytes and drops only the literal's terminator.
    template <std::size_t n>
    consteval explicit static_text(const char (&literal)[n]) noexcept :
        value_(literal, n > 0 && literal[n - 1] == '\0' ? n - 1 : n) {}

    consteval explicit static_text(std::string_view value) noexcept :
        value_(value) {}

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return value_;
    }

    [[nodiscard]] byte_view bytes() const noexcept {
        return as_bytes(value_);
    }

private:
    std::string_view value_{};
};

// Binary octets in static storage, checked at compile time.
class static_bytes final {
public:
    constexpr static_bytes() noexcept = default;

    template <std::size_t n>
    consteval explicit static_bytes(const std::byte (&literal)[n]) noexcept :
        value_(literal, n) {}

    consteval explicit static_bytes(byte_view value) noexcept :
        value_(value) {}

    [[nodiscard]] constexpr byte_view view() const noexcept {
        return value_;
    }

private:
    byte_view value_{};
};

// Zero-copy text held by a configuration or message value that outlives the
// call which set it -- cookie attributes, SSE fields, security header policies,
// Redis SCAN patterns, outbound request lines.
//
// It is a std::string_view that refuses to be built from an owning temporary.
// Those values are commonly stored and read back later, so binding one to a
// std::string rvalue would leave the stored view dangling at the point of use
// rather than at the point of the mistake. String literals, string_view values,
// and owning-string lvalues all remain valid inputs.
class borrowed_text final {
public:
    constexpr borrowed_text() noexcept = default;

    constexpr borrowed_text(std::string_view value) noexcept :
        value_(value) {}

    constexpr borrowed_text(const char* value) noexcept :
        value_(detail::http_borrowed_c_string_view(value)) {}

    template <typename traits_type, typename allocator_type>
    constexpr borrowed_text(const std::basic_string<char, traits_type, allocator_type>& value) noexcept :
        value_(value.data(), value.size()) {}

    template <detail::http_temporary_owning_char_string string>
    borrowed_text(string&&) = delete;

    constexpr borrowed_text& operator=(std::string_view value) noexcept {
        value_ = value;
        return *this;
    }

    constexpr borrowed_text& operator=(const char* value) noexcept {
        value_ = detail::http_borrowed_c_string_view(value);
        return *this;
    }

    template <typename traits_type, typename allocator_type>
    constexpr borrowed_text& operator=(const std::basic_string<char, traits_type, allocator_type>& value) noexcept {
        value_ = std::string_view(value.data(), value.size());
        return *this;
    }

    template <detail::http_temporary_owning_char_string string>
    borrowed_text& operator=(string&&) = delete;

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return value_;
    }

    [[nodiscard]] constexpr operator std::string_view() const noexcept {
        return value_;
    }

    [[nodiscard]] constexpr const char* data() const noexcept {
        return value_.data();
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return value_.size();
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return value_.empty();
    }

    friend constexpr bool operator==(borrowed_text left, borrowed_text right) noexcept {
        return left.value_ == right.value_;
    }

    friend constexpr bool operator==(borrowed_text left, std::string_view right) noexcept {
        return left.value_ == right;
    }

    friend constexpr bool operator==(borrowed_text left, const char* right) noexcept {
        return left.value_ == detail::http_borrowed_c_string_view(right);
    }

    template <typename traits_type, typename allocator_type>
    friend constexpr bool operator==(borrowed_text left, const std::basic_string<char, traits_type, allocator_type>& right) noexcept {
        return left.value_ == std::string_view(right.data(), right.size());
    }

private:
    std::string_view value_;
};

static_assert(sizeof(borrowed_text) == sizeof(std::string_view));

// Zero-copy element span held by an option or message-view struct. Accepts
// borrowed spans and contiguous owning-container lvalues while rejecting
// temporary owning containers (std::vector, std::array) and
// initializer_list values whose backing storage would expire before the struct
// is consumed.
template <typename element_type>
class borrowed_span final {
public:
    using value_type = std::remove_cv_t<element_type>;

    constexpr borrowed_span() noexcept = default;

    constexpr borrowed_span(std::span<const element_type> values) noexcept :
        values_(values) {}

    constexpr borrowed_span(std::span<element_type> values) noexcept
        requires(!std::is_const_v<element_type>)
        :
        values_(values) {}

    template <typename range_type>
        requires(!std::same_as<std::remove_cvref_t<range_type>, borrowed_span>) && (!std::same_as<std::remove_cvref_t<range_type>, std::span<const value_type>>) && (!std::same_as<std::remove_cvref_t<range_type>, std::span<value_type>>) && std::is_lvalue_reference_v<range_type&&> && std::ranges::contiguous_range<range_type> && std::ranges::sized_range<range_type> && std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, value_type> && std::constructible_from<std::span<const element_type>, range_type&>
    constexpr borrowed_span(range_type&& values) noexcept(noexcept(std::span<const element_type>(values))) :
        values_(values) {}

    template <detail::temporary_owning_contiguous_range<value_type> range_type>
    borrowed_span(range_type&&) = delete;

    constexpr borrowed_span(std::initializer_list<value_type>) = delete;

    constexpr borrowed_span& operator=(std::span<const element_type> values) noexcept {
        values_ = values;
        return *this;
    }

    constexpr borrowed_span& operator=(std::span<element_type> values) noexcept
        requires(!std::is_const_v<element_type>)
    {
        values_ = values;
        return *this;
    }

    template <typename range_type>
        requires(!std::same_as<std::remove_cvref_t<range_type>, borrowed_span>) && (!std::same_as<std::remove_cvref_t<range_type>, std::span<const value_type>>) && (!std::same_as<std::remove_cvref_t<range_type>, std::span<value_type>>) && std::is_lvalue_reference_v<range_type&&> && std::ranges::contiguous_range<range_type> && std::ranges::sized_range<range_type> && std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, value_type> && std::constructible_from<std::span<const element_type>, range_type&>
    constexpr borrowed_span& operator=(range_type&& values) noexcept(noexcept(std::span<const element_type>(values))) {
        values_ = std::span<const element_type>(values);
        return *this;
    }

    template <detail::temporary_owning_contiguous_range<value_type> range_type>
    borrowed_span& operator=(range_type&&) = delete;

    constexpr borrowed_span& operator=(std::initializer_list<value_type>) = delete;

    [[nodiscard]] constexpr std::span<const element_type> view() const noexcept {
        return values_;
    }

    [[nodiscard]] constexpr operator std::span<const element_type>() const noexcept {
        return values_;
    }

    [[nodiscard]] constexpr const element_type* data() const noexcept {
        return values_.data();
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return values_.size();
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return values_.empty();
    }

    [[nodiscard]] constexpr auto begin() const noexcept {
        return values_.begin();
    }

    [[nodiscard]] constexpr auto end() const noexcept {
        return values_.end();
    }

    [[nodiscard]] constexpr const element_type& front() const noexcept {
        return values_.front();
    }

    [[nodiscard]] constexpr const element_type& back() const noexcept {
        return values_.back();
    }

    [[nodiscard]] constexpr const element_type& operator[](std::size_t index) const noexcept {
        return values_[index];
    }

private:
    std::span<const element_type> values_{};
};

using borrowed_bytes = borrowed_span<std::byte>;

// Read-only element list taken by value as a function parameter and consumed
// before that function returns. Unlike borrowed_span it also binds a braced
// list and temporary containers: their storage lasts for the full call
// expression, which is all a synchronous consumer needs. It cannot be copied
// or moved; callers must not retain it or its views beyond that expression.
template <typename element_type>
class argument_list final {
public:
    using value_type = std::remove_cv_t<element_type>;

    constexpr argument_list() noexcept = default;

    constexpr argument_list(std::span<const element_type> values) noexcept :
        values_(values) {}

    constexpr argument_list(std::initializer_list<value_type> values) noexcept :
        values_(values.begin(), values.size()) {}

    template <typename range_type>
        requires(!std::same_as<std::remove_cvref_t<range_type>, argument_list>) && std::ranges::contiguous_range<range_type> && std::ranges::sized_range<range_type> && std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, value_type> && std::constructible_from<std::span<const element_type>, range_type&>
    constexpr argument_list(range_type&& values) noexcept(noexcept(std::span<const element_type>(values))) :
        values_(values) {}

    argument_list(const argument_list&) = delete;
    argument_list& operator=(const argument_list&) = delete;

    [[nodiscard]] constexpr std::span<const element_type> span() const& noexcept RUVIA_LIFETIMEBOUND {
        return values_;
    }
    std::span<const element_type> span() const&& = delete;

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return values_.size();
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return values_.empty();
    }

    [[nodiscard]] constexpr auto begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return values_.begin();
    }
    auto begin() const&& = delete;

    [[nodiscard]] constexpr auto end() const& noexcept RUVIA_LIFETIMEBOUND {
        return values_.end();
    }
    auto end() const&& = delete;

    [[nodiscard]] constexpr const element_type& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return values_[index];
    }
    const element_type& operator[](std::size_t) const&& = delete;

private:
    std::span<const element_type> values_{};
};

// Outcome of looking up one name in a collection that permits repeated names
// (received fields, JSON object members, SQL result columns). A repeated name
// never resolves to one of its occurrences.
enum class unique_lookup_status : unsigned char { absent,
    found,
    repeated };

// Result of looking up a name that must not resolve to one of several
// occurrences. value_ is meaningful only when found; a view or pointer value
// borrows the searched storage.
template <typename value_type>
struct unique_lookup final {
    unique_lookup_status status_{unique_lookup_status::absent};
    value_type value_{};

    // absent -> found(value) -> repeated (value cleared); repeated is terminal.
    constexpr void add_occurrence(value_type value) noexcept(noexcept(value_ = value) && noexcept(value_ = {})) {
        if (status_ == unique_lookup_status::absent) {
            value_ = value;
            status_ = unique_lookup_status::found;
        } else if (status_ == unique_lookup_status::found) {
            value_ = {};
            status_ = unique_lookup_status::repeated;
        }
    }
};

}  // namespace ruvia

namespace std::ranges {

template <typename element_type>
inline constexpr bool enable_borrowed_range<ruvia::borrowed_span<element_type>> = true;

}  // namespace std::ranges
