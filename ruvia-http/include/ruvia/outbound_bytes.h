#pragma once

#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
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

template <typename container_type>
concept outbound_shared_container = std::same_as<container_type, std::string> || std::same_as<container_type, std::vector<std::byte>>;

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

// A copyable lease on immutable bytes. The supplied owner must keep the
// selected storage alive and unchanged until the last lease is released.
class shared_bytes final {
public:
    template <detail::outbound_shared_container container_type>
    shared_bytes(std::shared_ptr<const container_type> owner) {
        require_owner(owner);
        const auto view = std::as_bytes(std::span(*owner));
        data_ = std::shared_ptr<const std::byte[]>(std::move(owner), view.data());
        size_ = view.size();
    }

    template <detail::outbound_shared_container container_type>
    shared_bytes(std::shared_ptr<const container_type> owner, std::size_t offset, std::size_t count) :
        shared_bytes(std::move(owner)) {
        select(offset, count);
    }

    // An array carries no extent: the caller supplies its readable byte count.
    template <std::same_as<const std::byte[]> array_type>
    shared_bytes(std::shared_ptr<array_type> owner, std::size_t size) :
        data_(std::move(owner)),
        size_(size) {
        require_owner(data_);
    }

    shared_bytes(const shared_bytes&) noexcept = default;
    shared_bytes(shared_bytes&& other) noexcept :
        data_(std::move(other.data_)),
        size_(std::exchange(other.size_, 0)) {}
    shared_bytes& operator=(shared_bytes replacement) noexcept {
        // Publish the complete range before releasing the previous owner.
        data_.swap(replacement.data_);
        std::swap(size_, replacement.size_);
        return *this;
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return size_;
    }
    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }
    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return {data_.get(), size_};
    }
    byte_view bytes() const&& = delete;
    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
        return as_chars(bytes());
    }
    std::string_view text() const&& = delete;

    [[nodiscard]] shared_bytes slice(std::size_t offset, std::size_t count) const {
        shared_bytes result(*this);
        result.select(offset, count);
        return result;
    }

private:
    template <typename owner_type>
    static void require_owner(const std::shared_ptr<owner_type>& owner) {
        if (!owner || owner.use_count() == 0) {
            throw std::invalid_argument("shared outbound bytes require an owner");
        }
    }

    void select(std::size_t offset, std::size_t count) {
        if (offset > size_ || count > size_ - offset) {
            throw std::invalid_argument("shared outbound byte range is outside the buffer");
        }
        const auto range = bytes().subspan(offset, count);
        data_ = std::shared_ptr<const std::byte[]>(std::move(data_), range.data());
        size_ = count;
    }

    std::shared_ptr<const std::byte[]> data_;
    std::size_t size_;
};

// Owns all outbound octets upon construction: borrowed inputs are copied once,
// while exact owning rvalues (std::string&&, std::vector<std::byte>&&, and any
// string_view/byte_view-convertible rvalue exposing take_text()/take_string() or
// take_bytes()) and shared immutable buffers are adopted in O(1) without
// copying. Empty inputs allocate no heap storage.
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

    outbound_bytes(shared_bytes shared) noexcept :
        storage_(std::move(shared)) {}

    template <detail::outbound_shared_container container_type>
    outbound_bytes(std::shared_ptr<const container_type> owner) :
        storage_(std::in_place_type<shared_bytes>, std::move(owner)) {}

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
    outbound_bytes(outbound_bytes&& other) noexcept :
        storage_(std::move(other.storage_)) {
        other.storage_.emplace<std::string>();
    }
    outbound_bytes& operator=(const outbound_bytes&) = delete;
    outbound_bytes& operator=(outbound_bytes&& other) noexcept {
        if (this == &other) {
            return *this;
        }
        // Publish both states before a retired owner's deleter can reenter.
        auto retired = std::move(storage_);
        storage_ = std::move(other.storage_);
        other.storage_.emplace<std::string>();
        return *this;
    }
    ~outbound_bytes() = default;

    [[nodiscard]] std::size_t size() const noexcept {
        return bytes().size();
    }

    [[nodiscard]] bool empty() const noexcept {
        return size() == 0;
    }

    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND {
        return as_chars(bytes());
    }
    std::string_view text() const&& = delete;

    [[nodiscard]] byte_view bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        if (const auto* text_value = std::get_if<std::string>(&storage_)) {
            return std::as_bytes(std::span<const char>(*text_value));
        }
        if (const auto* raw = std::get_if<std::vector<std::byte>>(&storage_)) {
            return byte_view(*raw);
        }
        return std::get<shared_bytes>(storage_).bytes();
    }
    byte_view bytes() const&& = delete;

    [[nodiscard]] const shared_bytes* shared() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<shared_bytes>(&storage_);
    }
    const shared_bytes* shared() const&& = delete;

    [[nodiscard]] std::string take_text() && {
        auto result = std::move(*this).move_or_copy_text();
        outbound_bytes retired(std::move(*this));
        return result;
    }
    std::string take_text() & = delete;

    [[nodiscard]] std::vector<std::byte> take_bytes() && {
        if (auto* raw = std::get_if<std::vector<std::byte>>(&storage_)) {
            auto moved = std::move(*raw);
            storage_.emplace<std::string>();
            return moved;
        }
        const auto view = bytes();
        std::vector<std::byte> copied(view.begin(), view.end());
        outbound_bytes retired(std::move(*this));
        return copied;
    }
    std::vector<std::byte> take_bytes() & = delete;

private:
    friend class http_response;

    // Leave any shared owner in place until the caller publishes an empty body.
    [[nodiscard]] std::string move_or_copy_text() && {
        if (auto* value = std::get_if<std::string>(&storage_)) {
            return std::move(*value);
        }
        return std::string(text());
    }

    std::variant<std::string, std::vector<std::byte>, shared_bytes> storage_;
};

}  // namespace ruvia
