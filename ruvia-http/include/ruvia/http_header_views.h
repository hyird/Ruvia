#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstring>
#include <iterator>
#include <optional>
#include <ranges>
#include <span>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/http_header.h"

namespace ruvia {

class http_response;
class http_response_headers;

namespace detail {
struct http_response_header_batch_access;
}  // namespace detail

// Field text must remain valid after the accessor returns.
template <typename field_type>
concept http_header_field = requires(const std::remove_reference_t<field_type>& field) {
    { field.name() } -> std::convertible_to<std::string_view>;
    { field.value() } -> std::convertible_to<std::string_view>;
    requires(!detail::http_temporary_owning_char_string<decltype(field.name())>);
    requires(!detail::http_temporary_owning_char_string<decltype(field.value())>);
};

template <typename range_type>
concept http_header_field_range = std::ranges::forward_range<const std::remove_cvref_t<range_type>> && std::ranges::sized_range<const std::remove_cvref_t<range_type>> && http_header_field<std::ranges::range_reference_t<const std::remove_cvref_t<range_type>>> && requires(std::ranges::iterator_t<const std::remove_cvref_t<range_type>> cursor) {
    // A local const reference must not hide an owning field's rvalue guards.
    requires std::is_reference_v<decltype(*cursor)> || requires {
        { (*cursor).name() } -> std::convertible_to<std::string_view>;
        { (*cursor).value() } -> std::convertible_to<std::string_view>;
    };
};

class http_header_range_view;

// A message exposing its fields through headers(). The range must survive the
// accessor call: return an lvalue reference or a borrowed range.
template <typename message_type>
concept http_header_field_message = !http_header_field_range<message_type> && requires(const std::remove_cvref_t<message_type>& message) {
    { message.headers() } -> http_header_field_range;
    requires std::ranges::borrowed_range<decltype(message.headers())>;
};

// Anything a function can read header fields from: a sized forward range of
// fields, a message exposing one through headers(), or an already bound view.
template <typename source_type>
concept http_header_field_source = std::same_as<std::remove_cvref_t<source_type>, http_header_range_view> || http_header_field_range<source_type> || http_header_field_message<source_type>;

// The single read-only header parameter: a type-erased view over a field
// range or message, so a function reading fields is declared once, as
// `const http_header_range_view&`, and accepts every header container. It
// borrows the source for the call that receives it and, like argument_list,
// also binds a temporary container: that storage lasts for the full call
// expression. The view is neither copyable nor movable; direct construction
// still requires the source storage to outlive the view.
class http_header_range_view final {
public:
    using accessor_type = http_header_view (*)(const void*, std::size_t) noexcept;

    constexpr http_header_range_view() noexcept = default;

    template <http_header_field_range range_type>
    constexpr http_header_range_view(const range_type& fields RUVIA_LIFETIMEBOUND) noexcept :
        http_header_range_view(fields, bind_range_tag{}) {}

    // A contiguous borrowed range (e.g. span) supplies a data pointer. The
    // view does not retain the range object itself.
    template <http_header_field_range range_type>
        requires std::ranges::contiguous_range<const range_type> && std::ranges::borrowed_range<range_type>
    constexpr http_header_range_view(const range_type& fields) noexcept :
        http_header_range_view(fields, bind_range_tag{}) {}

    template <http_header_field_message message_type>
    constexpr http_header_range_view(const message_type& message RUVIA_LIFETIMEBOUND) noexcept :
        http_header_range_view(message.headers(), bind_range_tag{}) {
        using header_range = decltype(message.headers());
        static_assert(std::same_as<std::remove_cvref_t<header_range>, http_header_range_view> || std::ranges::contiguous_range<header_range> || std::is_lvalue_reference_v<header_range>,
            "A non-contiguous message header range other than http_header_range_view must be returned by reference");
    }

    http_header_range_view(const http_header_range_view&) = delete;
    http_header_range_view& operator=(const http_header_range_view&) = delete;

    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return size_;
    }

    [[nodiscard]] constexpr bool empty() const noexcept {
        return size_ == 0;
    }

    [[nodiscard]] constexpr http_header_view operator[](std::size_t index) const noexcept {
        return at_(data_, index);
    }

    // Iteration is linear for every source; indexed access to a forward-only
    // source advances from its beginning.

    class iterator final {
    public:
        using iterator_concept = std::forward_iterator_tag;
        using iterator_category = std::input_iterator_tag;
        using value_type = http_header_view;
        using difference_type = std::ptrdiff_t;

        constexpr iterator() noexcept = default;
        constexpr iterator(const void* data, accessor_type at, std::size_t index) noexcept :
            data_(data),
            at_(at),
            index_(index) {}

        iterator(const void* data, accessor_type at, std::size_t index,
            void (*begin_cursor)(const void*, std::byte*) noexcept,
            http_header_view (*read_cursor)(const std::byte*) noexcept,
            void (*next_cursor)(std::byte*) noexcept) noexcept :
            iterator(data, at, index) {
            read_cursor_ = read_cursor;
            next_cursor_ = next_cursor;
            begin_cursor(data, cursor_.data());
        }

        [[nodiscard]] constexpr http_header_view operator*() const noexcept {
            return read_cursor_ != nullptr ? read_cursor_(cursor_.data()) : at_(data_, index_);
        }
        constexpr iterator& operator++() noexcept {
            if (next_cursor_ != nullptr) {
                next_cursor_(cursor_.data());
            }
            ++index_;
            return *this;
        }
        constexpr iterator operator++(int) noexcept {
            auto copy = *this;
            ++*this;
            return copy;
        }
        [[nodiscard]] friend constexpr bool operator==(const iterator& left, const iterator& right) noexcept {
            return left.data_ == right.data_ && left.index_ == right.index_;
        }

    private:
        const void* data_{nullptr};
        accessor_type at_{nullptr};
        std::size_t index_{0};
        std::array<std::byte, 4 * sizeof(void*)> cursor_{};
        http_header_view (*read_cursor_)(const std::byte*) noexcept {nullptr};
        void (*next_cursor_)(std::byte*) noexcept {nullptr};
    };

    [[nodiscard]] constexpr iterator begin() const noexcept {
        if (begin_cursor_ != nullptr) {
            return {data_, at_, 0, begin_cursor_, read_cursor_, next_cursor_};
        }
        return {data_, at_, 0};
    }

    [[nodiscard]] constexpr iterator end() const noexcept {
        return {data_, at_, size_};
    }

private:
    struct bind_range_tag final {};

    template <typename field_type>
    [[nodiscard]] static constexpr http_header_view project(const field_type& field) noexcept {
        if constexpr (requires { { field.forwarded() } -> std::same_as<bool>; }) {
            if (field.forwarded()) {
                return http_header_view::forward(field.name(), field.value());
            }
        }
        return {field.name(), field.value()};
    }

    // A message can already return an erased view. Retain its underlying
    // source and cursor operations, not a pointer to its temporary wrapper.
    constexpr http_header_range_view(const http_header_range_view& fields, bind_range_tag) noexcept :
        data_(fields.data_),
        size_(fields.size_),
        at_(fields.at_),
        begin_cursor_(fields.begin_cursor_),
        read_cursor_(fields.read_cursor_),
        next_cursor_(fields.next_cursor_) {}

    template <http_header_field_range range_type>
    constexpr http_header_range_view(const range_type& fields, bind_range_tag) noexcept :
        size_(std::ranges::size(fields)) {
        if constexpr (std::ranges::contiguous_range<const range_type>) {
            data_ = std::ranges::data(fields);
            at_ = +[](const void* base, std::size_t index) noexcept -> http_header_view {
                const auto& field = static_cast<const std::ranges::range_value_t<const range_type>*>(base)[index];
                return project(field);
            };
        } else {
            using cursor_type = std::ranges::iterator_t<const range_type>;
            static_assert(std::is_trivially_copyable_v<cursor_type> && sizeof(cursor_type) <= cursor_bytes,
                "Non-contiguous header iterators must fit the allocation-free cursor");
            data_ = &fields;
            at_ = +[](const void* base, std::size_t index) noexcept -> http_header_view {
                const auto& field = *std::ranges::next(std::ranges::begin(*static_cast<const range_type*>(base)), static_cast<std::ranges::range_difference_t<const range_type>>(index));
                return project(field);
            };
            begin_cursor_ = +[](const void* base, std::byte* storage) noexcept {
                const auto cursor = std::ranges::begin(*static_cast<const range_type*>(base));
                std::memcpy(storage, &cursor, sizeof(cursor));
            };
            read_cursor_ = +[](const std::byte* storage) noexcept -> http_header_view {
                cursor_type cursor;
                std::memcpy(&cursor, storage, sizeof(cursor));
                const auto& field = *cursor;
                return project(field);
            };
            next_cursor_ = +[](std::byte* storage) noexcept {
                cursor_type cursor;
                std::memcpy(&cursor, storage, sizeof(cursor));
                ++cursor;
                std::memcpy(storage, &cursor, sizeof(cursor));
            };
        }
    }

    const void* data_{nullptr};
    static constexpr std::size_t cursor_bytes = 4 * sizeof(void*);
    std::size_t size_{0};
    accessor_type at_{nullptr};
    void (*begin_cursor_)(const void*, std::byte*) noexcept {nullptr};
    http_header_view (*read_cursor_)(const std::byte*) noexcept {nullptr};
    void (*next_cursor_)(std::byte*) noexcept {nullptr};
};

template <typename source_type>
concept http_borrowed_header_source = http_header_field_source<source_type> &&
    (std::is_lvalue_reference_v<source_type&&> ||
        (http_header_field_range<source_type> && std::ranges::borrowed_range<source_type>) ||
        (http_header_field_message<source_type> && requires(source_type&& source) {
            { std::forward<source_type>(source).headers() } -> http_header_field_range;
            requires std::ranges::borrowed_range<decltype(std::forward<source_type>(source).headers())>;
        }));

namespace detail {

template <http_borrowed_header_source source_type>
[[nodiscard]] constexpr decltype(auto) http_lookup_header_lines(source_type&& source) noexcept {
    if constexpr (!http_header_field_message<source_type>) {
        return std::as_const(source);
    } else if constexpr (std::is_lvalue_reference_v<source_type&&>) {
        return std::as_const(source).headers();
    } else {
        // The borrow check for a temporary message applies to this overload.
        return std::forward<source_type>(source).headers();
    }
}

}  // namespace detail

// Case-insensitive field-name match over any header field source; stops at
// the second occurrence. The found value borrows the source's field storage.
// Only lvalue owners and borrowed views (including temporary spans) may escape.
template <http_borrowed_header_source source_type>
[[nodiscard]] constexpr http_unique_field_lookup find_unique_http_header(source_type&& fields, std::string_view name) noexcept {
    const auto& lines = detail::http_lookup_header_lines(std::forward<source_type>(fields));
    http_unique_field_lookup result;
    for (const auto& field : lines) {
        if (http_ascii_equals_ignore_case(field.name(), name)) {
            result.add_occurrence(field.value());
            if (result.status_ == unique_lookup_status::repeated) {
                break;
            }
        }
    }
    return result;
}

// Singular convenience accessors over received fields select the first
// matching field line (see doc/ruvia-http.md#api-http-header-views-h) without copying its value.
template <http_borrowed_header_source source_type>
[[nodiscard]] constexpr std::optional<std::string_view> find_first_http_header(source_type&& fields, std::string_view name) noexcept {
    const auto& lines = detail::http_lookup_header_lines(std::forward<source_type>(fields));
    for (const auto& field : lines) {
        if (http_ascii_equals_ignore_case(field.name(), name)) {
            return std::string_view(field.value());
        }
    }
    return std::nullopt;
}

// The single mutable header parameter: a header container edited in place,
// so a function rewriting fields is declared once and accepts an lvalue
// std::vector<http_header>, http_response_headers or http_response. A
// response target keeps its own field rules: names and values are validated
// and a rejected one throws std::invalid_argument. The container is borrowed
// for the duration of the call that receives this parameter.
//
// Each operation below either applies completely or leaves the container
// unchanged, and the removals cannot fail. An edit that writes more than once
// goes through transact().
class editable_http_headers final {
public:
    editable_http_headers(std::vector<http_header>& fields RUVIA_LIFETIMEBOUND) noexcept :
        target_(&fields) {}
    editable_http_headers(http_response_headers& block RUVIA_LIFETIMEBOUND) noexcept :
        target_(&block) {}
    editable_http_headers(http_response& response RUVIA_LIFETIMEBOUND) noexcept;

    // Current field lines. Any mutation below invalidates the view.
    [[nodiscard]] http_header_range_view headers() const noexcept;
    // Erases every line named `name` (case-insensitive); a name no field can
    // carry erases nothing. `name` may borrow from one of this container's own lines.
    void remove(std::string_view name) noexcept;
    // Erases every line whose name `matches`.
    template <typename predicate_type>
        requires std::is_nothrow_invocable_r_v<bool, predicate_type&, std::string_view>
    void remove_if(predicate_type&& matches) noexcept {
        auto invoke = [&matches](std::string_view field_name) noexcept -> bool {
            return static_cast<bool>(matches(field_name));
        };
        remove_matching(&invoke, [](void* context, std::string_view field_name) noexcept -> bool {
            return (*static_cast<decltype(invoke)*>(context))(field_name);
        });
    }
    // Leaves exactly one line for `name`: the first existing line is replaced
    // and later ones are erased, or the line is added.
    void set(std::string_view name, std::string_view value);
    // Adds one more line for `name`, keeping existing ones.
    void append(std::string_view name, std::string_view value);

    // Runs a multi-write edit as one atomic header transaction. Every target
    // (std::vector<http_header>, http_response_headers, or http_response) is
    // edited through a staged candidate copy (with room for `additional_fields`
    // more lines) and published via a noexcept swap/commit only after `edit`
    // returns, so a throwing write leaves the target unchanged.
    template <std::invocable<editable_http_headers> edit_type>
    void transact(edit_type edit, std::size_t additional_fields = 0) {
        run_transaction(
            [](void* callable, editable_http_headers candidate) {
            (*static_cast<edit_type*>(callable))(candidate);
        },
            &edit, additional_fields);
    }

private:
    friend struct detail::http_response_header_batch_access;

    void remove_matching(void* context, bool (*matches)(void*, std::string_view) noexcept) noexcept;
    void run_transaction(void (*edit)(void* callable, editable_http_headers candidate), void* callable, std::size_t additional_fields);

    std::variant<std::vector<http_header>*, http_response_headers*> target_;
};

// Options borrow either a packed owner or a contiguous sequence of field views.
// Never store a pointer to the caller's span object.
class borrowed_response_headers final {
public:
    constexpr borrowed_response_headers() noexcept = default;
    constexpr borrowed_response_headers(const response_headers& fields RUVIA_LIFETIMEBOUND) noexcept :
        block_(&fields) {}
    borrowed_response_headers(const response_headers&&) = delete;

    template <typename range_type>
        requires(!std::same_as<std::remove_cvref_t<range_type>, borrowed_response_headers> && std::constructible_from<borrowed_http_headers, range_type&&>)
    constexpr borrowed_response_headers(range_type&& fields) noexcept(noexcept(borrowed_http_headers(std::forward<range_type>(fields)))) :
        lines_(std::forward<range_type>(fields)) {}

    [[nodiscard]] bool empty() const noexcept {
        return block_ ? block_->empty() : lines_.empty();
    }
    // Only the span representation borrows an external descriptor array.
    [[nodiscard]] std::span<const http_header_view> descriptors() const noexcept {
        return lines_.view();
    }
    [[nodiscard]] http_header_range_view view() const noexcept {
        if (block_) {
            return http_header_range_view(*block_);
        }
        return http_header_range_view(lines_.view());
    }

private:
    borrowed_http_headers lines_{};
    const response_headers* block_{};
};

}  // namespace ruvia

namespace std::ranges {

template <>
inline constexpr bool enable_borrowed_range<ruvia::http_header_range_view> = true;

}  // namespace std::ranges
