#pragma once

#include <concepts>
#include <cstddef>
#include <cstring>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"

namespace ruvia {

namespace detail {

template <typename source_type>
concept outbound_takes_text = requires(source_type&& value) {
    { std::move(value).take_text() } -> std::same_as<std::string>;
};

template <typename source_type>
concept outbound_take_string_source =
    !std::is_lvalue_reference_v<source_type> &&
    !std::is_const_v<std::remove_reference_t<source_type>> &&
    std::convertible_to<const std::remove_cvref_t<source_type>&, std::string_view> &&
    (outbound_takes_text<source_type> || requires(source_type&& value) {
        { std::move(value).take_string() } -> std::same_as<std::string>;
    });

template <outbound_take_string_source source_type>
    requires outbound_takes_text<source_type>
[[nodiscard]] std::string take_outbound_text(source_type&& value) noexcept(noexcept(std::move(value).take_text())) {
    return std::move(value).take_text();
}

template <outbound_take_string_source source_type>
    requires(!outbound_takes_text<source_type>)
[[nodiscard]] std::string take_outbound_text(source_type&& value) noexcept(noexcept(std::move(value).take_string())) {
    return std::move(value).take_string();
}

template <typename source_type>
[[nodiscard]] constexpr std::string_view outbound_text_view(source_type&& text) noexcept(std::is_nothrow_convertible_v<source_type&&, std::string_view>) {
    using decayed_type = std::decay_t<source_type>;
    if constexpr (std::is_pointer_v<decayed_type> && std::same_as<std::remove_cv_t<std::remove_pointer_t<decayed_type>>, char>) {
        return http_borrowed_c_string_view(text);
    } else {
        return static_cast<std::string_view>(std::forward<source_type>(text));
    }
}

template <typename source_type>
concept outbound_take_bytes_source =
    !std::is_lvalue_reference_v<source_type> &&
    !std::is_const_v<std::remove_reference_t<source_type>> &&
    !outbound_take_string_source<source_type> &&
    std::convertible_to<const std::remove_cvref_t<source_type>&, byte_view> &&
    requires(source_type&& value) {
        { std::move(value).take_bytes() } -> std::same_as<std::vector<std::byte>>;
    };

}  // namespace detail

// Owns all outbound octets upon construction: borrowed inputs are copied once,
// while exact owning rvalues (std::string&&, std::vector<std::byte>&&, and any
// string_view/byte_view-convertible rvalue exposing take_text()/take_string() or
// take_bytes()) are adopted in O(1) without copying. Empty inputs allocate no
// heap storage.
class outbound_bytes final {
public:
    outbound_bytes() noexcept = default;
    outbound_bytes(std::nullptr_t) = delete;

    template <std::same_as<std::string> string_type>
    outbound_bytes(string_type&& owned) noexcept :
        storage_(std::in_place_type<std::string>, std::move(owned)) {}

    template <std::same_as<std::vector<std::byte>> vector_type>
    outbound_bytes(vector_type&& owned) noexcept :
        storage_(std::in_place_type<std::vector<std::byte>>, std::move(owned)) {}

    template <typename source_type>
        requires(!std::same_as<std::remove_cvref_t<source_type>, outbound_bytes> &&
            detail::outbound_take_string_source<source_type>)
    outbound_bytes(source_type&& owned) noexcept(noexcept(detail::take_outbound_text(std::move(owned)))) :
        storage_(std::in_place_type<std::string>, detail::take_outbound_text(std::move(owned))) {}

    template <typename source_type>
        requires(!std::same_as<std::remove_cvref_t<source_type>, outbound_bytes> &&
            detail::outbound_take_bytes_source<source_type>)
    outbound_bytes(source_type&& owned) noexcept(noexcept(std::move(owned).take_bytes())) :
        storage_(std::in_place_type<std::vector<std::byte>>, std::move(owned).take_bytes()) {}

    template <typename source_type>
        requires(!std::same_as<std::remove_cvref_t<source_type>, outbound_bytes> &&
            !std::same_as<source_type, std::string> &&
            !detail::outbound_take_string_source<source_type> &&
            !detail::outbound_take_bytes_source<source_type> &&
            std::convertible_to<source_type&&, std::string_view>)
    outbound_bytes(source_type&& text) :
        storage_(std::in_place_type<std::string>, detail::outbound_text_view(std::forward<source_type>(text))) {}

    template <typename source_type>
        requires(!std::same_as<std::remove_cvref_t<source_type>, outbound_bytes> &&
            !std::same_as<source_type, std::vector<std::byte>> &&
            !detail::outbound_take_string_source<source_type> &&
            !detail::outbound_take_bytes_source<source_type> &&
            !std::convertible_to<source_type&&, std::string_view> &&
            std::convertible_to<source_type&&, byte_view>)
    outbound_bytes(source_type&& raw_bytes) :
        storage_(std::in_place_type<std::string>, as_chars(byte_view(std::forward<source_type>(raw_bytes)))) {}

    outbound_bytes(const outbound_bytes&) = delete;
    outbound_bytes(outbound_bytes&&) noexcept = default;
    outbound_bytes& operator=(const outbound_bytes&) = delete;
    outbound_bytes& operator=(outbound_bytes&&) noexcept = default;
    ~outbound_bytes() = default;

    [[nodiscard]] std::size_t size() const noexcept {
        if (const auto* text = std::get_if<std::string>(&storage_)) {
            return text->size();
        }
        return std::get<std::vector<std::byte>>(storage_).size();
    }

    [[nodiscard]] bool empty() const noexcept {
        return size() == 0;
    }

    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* text_value = std::get_if<std::string>(&storage_)) {
            return *text_value;
        }
        return as_chars(byte_view(std::get<std::vector<std::byte>>(storage_)));
    }
    std::string_view text() const&& = delete;

    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* text_value = std::get_if<std::string>(&storage_)) {
            return std::as_bytes(std::span<const char>(*text_value));
        }
        return byte_view(std::get<std::vector<std::byte>>(storage_));
    }
    byte_view bytes() const&& = delete;

    [[nodiscard]] std::string take_text() && {
        if (auto* text_value = std::get_if<std::string>(&storage_)) {
            return std::move(*text_value);
        }
        const auto& raw = std::get<std::vector<std::byte>>(storage_);
        std::string copied;
        if (!raw.empty()) {
            copied.assign(reinterpret_cast<const char*>(raw.data()), raw.size());
        }
        storage_.emplace<std::string>();
        return copied;
    }
    std::string take_text() & = delete;

    [[nodiscard]] std::vector<std::byte> take_bytes() && {
        if (auto* raw = std::get_if<std::vector<std::byte>>(&storage_)) {
            auto moved = std::move(*raw);
            storage_.emplace<std::string>();
            return moved;
        }
        const auto& text_value = std::get<std::string>(storage_);
        std::vector<std::byte> copied;
        if (!text_value.empty()) {
            copied.resize(text_value.size());
            std::memcpy(copied.data(), text_value.data(), text_value.size());
        }
        std::get<std::string>(storage_) = {};
        return copied;
    }
    std::vector<std::byte> take_bytes() & = delete;

private:
    std::variant<std::string, std::vector<std::byte>> storage_;
};

}  // namespace ruvia
