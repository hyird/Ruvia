#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/json_value.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_containers.h"
#include "ruvia/model_json.h"
#include "ruvia/model_scalars.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

namespace detail {

template <typename t_type>
inline constexpr bool is_character_type =
    std::same_as<t_type, char> || std::same_as<t_type, signed char> || std::same_as<t_type, unsigned char> ||
    std::same_as<t_type, wchar_t> || std::same_as<t_type, char8_t> || std::same_as<t_type, char16_t> || std::same_as<t_type, char32_t>;

}  // namespace detail

// Lightweight move-only mutable dynamic JSON builder and DOM value for
// constructing or transforming dynamic JSON payloads without third-party JSON
// dependencies. Objects are backed by model_map<mutable_json> (O(1) hash lookup
// with insertion-order preservation and automatic key deduplication).
// Enforces JSON invariants eagerly at construction and mutation: non-finite
// floating-point numbers, null C-string pointers, and invalid UTF-8 strings or
// object keys throw std::invalid_argument.
class mutable_json final {
public:
    using array_type = std::vector<mutable_json>;
    using object_type = model_map<mutable_json>;

    mutable_json() noexcept :
        storage_(std::nullptr_t{}) {}
    mutable_json(std::nullptr_t) noexcept :
        storage_(std::nullptr_t{}) {}
    mutable_json(bool value) noexcept :
        storage_(value) {}

    template <std::signed_integral integer_type>
        requires(!std::same_as<integer_type, bool> && !detail::is_character_type<integer_type>)
    mutable_json(integer_type value) noexcept :
        storage_(static_cast<std::int64_t>(value)) {}

    template <std::unsigned_integral integer_type>
        requires(!std::same_as<integer_type, bool> && !detail::is_character_type<integer_type>)
    mutable_json(integer_type value) noexcept :
        storage_(static_cast<std::uint64_t>(value)) {}

    mutable_json(double value);
    mutable_json(float value);
    mutable_json(std::string value);
    mutable_json(std::string_view value);
    mutable_json(const char* value);
    explicit mutable_json(array_type items) noexcept :
        storage_(std::move(items)) {}
    explicit mutable_json(object_type&& members);

    template <bool object_only, bool borrowed>
    explicit mutable_json(const basic_json_token<object_only, borrowed>& value) :
        mutable_json(materialize(detail::json_token_options_access::cursor(value))) {}

    template <json_object_model model_type>
    explicit mutable_json(const model_type& model) :
        mutable_json(materialize_storage(detail::encode_json_token(model))) {}

    mutable_json(const mutable_json&) = delete;
    mutable_json& operator=(const mutable_json&) = delete;
    mutable_json(mutable_json&& other) noexcept;
    mutable_json& operator=(mutable_json&& other);
    ~mutable_json() noexcept;

    [[nodiscard]] mutable_json clone() const;

    [[nodiscard]] static mutable_json object();

    [[nodiscard]] static mutable_json array() noexcept {
        return mutable_json(array_type{});
    }

    [[nodiscard]] json_node_kind kind() const noexcept;
    [[nodiscard]] bool is_null() const noexcept {
        return kind() == json_node_kind::null;
    }
    [[nodiscard]] bool is_object() const noexcept {
        return kind() == json_node_kind::object;
    }
    [[nodiscard]] bool is_array() const noexcept {
        return kind() == json_node_kind::array;
    }

    // Object mutation (throws std::logic_error if not an object, std::invalid_argument on invalid UTF-8 key).
    mutable_json& set(std::string_view key, mutable_json&& value) & RUVIA_LIFETIMEBOUND;
    mutable_json&& set(std::string_view key, mutable_json&& value) && RUVIA_LIFETIMEBOUND {
        set(key, std::move(value));
        return std::move(*this);
    }
    mutable_json& set_null(std::string_view key) & RUVIA_LIFETIMEBOUND {
        return set(key, mutable_json(nullptr));
    }
    bool erase(std::string_view key) &;
    [[nodiscard]] bool contains(std::string_view key) const noexcept;
    [[nodiscard]] mutable_json* find(std::string_view key) & noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const mutable_json* find(std::string_view key) const& noexcept RUVIA_LIFETIMEBOUND;
    const mutable_json* find(std::string_view) const&& = delete;
    [[nodiscard]] object_type& as_object() & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const object_type& as_object() const& RUVIA_LIFETIMEBOUND;
    const object_type& as_object() const&& = delete;

    // Array mutation (throws std::logic_error if not an array).
    mutable_json& push_back(mutable_json&& value) & RUVIA_LIFETIMEBOUND;
    mutable_json&& push_back(mutable_json&& value) && RUVIA_LIFETIMEBOUND {
        push_back(std::move(value));
        return std::move(*this);
    }
    [[nodiscard]] array_type& as_array() & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const array_type& as_array() const& RUVIA_LIFETIMEBOUND;
    const array_type& as_array() const&& = delete;

    void append_to(std::string& output) const;
    [[nodiscard]] std::string to_json_string() const;
    [[nodiscard]] json_value to_json_value() const;
    [[nodiscard]] json_object to_json_object() const;

private:
    friend struct detail::model_move_guard;

    struct raw_token final {
        std::string text_;
        json_node_kind kind_;
        std::uint32_t payload_{0};
    };

    explicit mutable_json(raw_token token) noexcept :
        storage_(std::move(token)) {}

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept;

    void append_to_sink(detail::json_indexing_wire_sink& sink) const;

    [[nodiscard]] static mutable_json materialize(detail::indexed_json_cursor cursor);
    [[nodiscard]] static mutable_json materialize_storage(const detail::json_token_storage& storage);

    using storage_type = std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t, double, std::string, array_type, std::unique_ptr<object_type>, raw_token>;
    storage_type storage_;
};

// Constrain deduction so implicit builder constructors don't make unrelated
// types (e.g. pointers convertible to bool) JSON serializable.
template <std::same_as<mutable_json> value_type>
inline void append_json(std::string& output, const value_type& value) {
    value.append_to(output);
}

template <std::same_as<mutable_json> value_type>
[[nodiscard]] inline std::string to_json(const value_type& value) {
    return value.to_json_string();
}

namespace detail {

// In-place insertion can adopt a whole subtree without a mutable_json wrapper.
template <>
inline constexpr bool adopts_model_argument<mutable_json, mutable_json::object_type> = true;
template <>
inline constexpr bool adopts_model_argument<mutable_json, mutable_json::array_type> = true;

template <typename token_type>
[[nodiscard]] token_type merge_json_documents(indexed_json_cursor target, indexed_json_cursor patch, json_parse_options options);

}  // namespace detail

// RFC 7396 JSON Merge Patch.
template <bool object_only, bool target_borrowed, bool patch_borrowed>
[[nodiscard]] basic_json_token<object_only, false> json_merge_patch(const basic_json_token<object_only, target_borrowed>& target, const basic_json_token<object_only, patch_borrowed>& patch, json_parse_options options = {}) {
    return detail::merge_json_documents<basic_json_token<object_only, false>>(detail::json_token_options_access::cursor(target), detail::json_token_options_access::cursor(patch), options);
}

}  // namespace ruvia
