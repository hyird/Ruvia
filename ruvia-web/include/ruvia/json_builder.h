#pragma once

#include <concepts>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/json_value.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_scalars.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

// Lightweight mutable dynamic JSON builder and DOM value for constructing or
// transforming dynamic JSON payloads without third-party JSON dependencies.
// Objects preserve insertion order and deduplicate keys on set().
class mutable_json final {
public:
    using array_type = std::vector<mutable_json>;
    using member_type = std::pair<std::string, mutable_json>;
    using object_type = std::vector<member_type>;

    // Pre-encoded validated JSON token (used when embedding json_value /
    // json_object / RUVIA_MODEL directly without re-parsing).
    struct raw_token final {
        std::string text_;
        json_node_kind kind_;
    };

    mutable_json() noexcept :
        storage_(std::nullptr_t{}) {}
    mutable_json(std::nullptr_t) noexcept :
        storage_(std::nullptr_t{}) {}
    mutable_json(bool value) noexcept :
        storage_(value) {}

    template <std::signed_integral integer_type>
        requires(!std::same_as<integer_type, bool>)
    mutable_json(integer_type value) noexcept :
        storage_(static_cast<std::int64_t>(value)) {}

    template <std::unsigned_integral integer_type>
        requires(!std::same_as<integer_type, bool>)
    mutable_json(integer_type value) noexcept :
        storage_(static_cast<std::uint64_t>(value)) {}

    mutable_json(double value) noexcept :
        storage_(value) {}
    mutable_json(float value) noexcept :
        storage_(static_cast<double>(value)) {}
    mutable_json(std::string value) noexcept :
        storage_(std::move(value)) {}
    mutable_json(std::string_view value) :
        storage_(std::string(value)) {}
    mutable_json(const char* value) :
        storage_(std::string(value != nullptr ? value : "")) {}
    explicit mutable_json(array_type items) noexcept :
        storage_(std::move(items)) {}
    explicit mutable_json(object_type members) noexcept :
        storage_(std::move(members)) {}
    template <bool object_only, bool borrowed>
    explicit mutable_json(const basic_json_token<object_only, borrowed>& value) :
        mutable_json(raw_token{std::string(value.view()), value.kind()}) {}

    template <ruvia_model model_type>
    explicit mutable_json(const model_type& model) :
        storage_(raw_token{detail::serialize_json_value(model), json_node_kind::object}) {}

    [[nodiscard]] static mutable_json object() noexcept {
        return mutable_json(object_type{});
    }

    [[nodiscard]] static mutable_json array() noexcept {
        return mutable_json(array_type{});
    }

    // Unlike direct embedding, materialize editable containers. Scalar tokens
    // keep their validated spelling, without typed extraction or rounding.
    template <bool object_only, bool borrowed>
    [[nodiscard]] static mutable_json from_json(const basic_json_token<object_only, borrowed>& value) {
        return materialize(detail::json_token_options_access::cursor(value));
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

    // Object mutation (throws std::logic_error if not an object).
    mutable_json& set(std::string_view key, mutable_json value) & RUVIA_LIFETIMEBOUND;
    mutable_json&& set(std::string_view key, mutable_json value) && RUVIA_LIFETIMEBOUND {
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
    mutable_json& push_back(mutable_json value) & RUVIA_LIFETIMEBOUND;
    mutable_json&& push_back(mutable_json value) && RUVIA_LIFETIMEBOUND {
        push_back(std::move(value));
        return std::move(*this);
    }
    [[nodiscard]] array_type& as_array() & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const array_type& as_array() const& RUVIA_LIFETIMEBOUND;
    const array_type& as_array() const&& = delete;

    void append_to(std::string& output) const;
    [[nodiscard]] std::string to_json_string() const;
    [[nodiscard]] json_value to_json_value(model_parse_options options = {}) const;
    [[nodiscard]] json_object to_json_object(model_parse_options options = {}) const;

private:
    explicit mutable_json(raw_token token) noexcept :
        storage_(std::move(token)) {}
    [[nodiscard]] static mutable_json materialize(detail::indexed_json_cursor cursor);

    using storage_type = std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t, double, std::string, array_type, object_type, raw_token>;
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

template <typename token_type>
[[nodiscard]] token_type merge_json_documents(indexed_json_cursor target, indexed_json_cursor patch, model_parse_options options);

}  // namespace detail

// RFC 7396 JSON Merge Patch. A non-object patch replaces the target. Objects
// merge recursively, with null deleting a member and non-object targets
// treated as {}. Output limits apply even to replacements and empty patches.
// Ambiguous updates (duplicate patch names or multiple targets for one name)
// and results outside the requested limits throw std::runtime_error.
template <bool object_only, bool target_borrowed, bool patch_borrowed>
[[nodiscard]] basic_json_token<object_only, false> json_merge_patch(const basic_json_token<object_only, target_borrowed>& target, const basic_json_token<object_only, patch_borrowed>& patch, model_parse_options options = {}) {
    return detail::merge_json_documents<basic_json_token<object_only, false>>(detail::json_token_options_access::cursor(target), detail::json_token_options_access::cursor(patch), options);
}

}  // namespace ruvia
