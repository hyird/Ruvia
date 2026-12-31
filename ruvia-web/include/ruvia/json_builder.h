#pragma once

#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/decimal_text.h"
#include "ruvia/http_date.h"
#include "ruvia/json_value.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_scalars.h"
#include "ruvia/model_schema.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

namespace detail {

template <typename t_type>
inline constexpr bool is_character_type =
    std::same_as<t_type, char> || std::same_as<t_type, signed char> || std::same_as<t_type, unsigned char> ||
    std::same_as<t_type, wchar_t> || std::same_as<t_type, char8_t> || std::same_as<t_type, char16_t> || std::same_as<t_type, char32_t>;

struct mutable_json_access;

}  // namespace detail

// Lightweight mutable dynamic JSON builder and DOM value for constructing or
// transforming dynamic JSON payloads without third-party JSON dependencies.
// Objects preserve insertion order and deduplicate keys on set().
// Enforces JSON invariants eagerly at construction and mutation: non-finite
// floating-point numbers, null C-string pointers, and invalid UTF-8 strings or
// object keys throw std::invalid_argument.
class mutable_json final {
public:
    using array_type = std::vector<mutable_json>;
    using member_type = std::pair<std::string, mutable_json>;
    using object_type = std::vector<member_type>;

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
    mutable_json(model_string&& value) noexcept :
        storage_(std::move(value).take_string()) {}
    mutable_json(const model_string& value) :
        storage_(std::string(value.view())) {}
    mutable_json(std::string_view value);
    mutable_json(const char* value);
    explicit mutable_json(array_type items) noexcept :
        storage_(std::move(items)) {}
    explicit mutable_json(object_type members);
    template <bool object_only, bool borrowed>
    explicit mutable_json(const basic_json_token<object_only, borrowed>& value) :
        mutable_json(materialize(detail::json_token_options_access::cursor(value))) {}

    template <ruvia_model model_type>
    explicit mutable_json(const model_type& model);

    [[nodiscard]] static mutable_json object() noexcept {
        return mutable_json(object_type{});
    }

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
    friend struct detail::mutable_json_access;

    struct raw_token final {
        std::string text_;
        json_node_kind kind_;
    };

    struct trusted_object_tag final {};

    explicit mutable_json(raw_token token) noexcept :
        storage_(std::move(token)) {}
    mutable_json(trusted_object_tag, object_type members) noexcept :
        storage_(std::move(members)) {}

    [[nodiscard]] static mutable_json materialize(detail::indexed_json_cursor cursor);

    using storage_type = std::variant<std::nullptr_t, bool, std::int64_t, std::uint64_t, double, std::string, array_type, object_type, raw_token>;
    storage_type storage_;
};

namespace detail {

struct mutable_json_access final {
    [[nodiscard]] static mutable_json from_trusted_object(mutable_json::object_type members) noexcept {
        return mutable_json(mutable_json::trusted_object_tag{}, std::move(members));
    }

    [[nodiscard]] static mutable_json from_raw_number(std::string text) noexcept {
        return mutable_json(mutable_json::raw_token{std::move(text), json_node_kind::number});
    }

    template <typename model_type>
    static void append_model_members(mutable_json::object_type& out, const model_type& value, std::optional<json_discriminator> discriminator = std::nullopt);

    template <typename value_type, bytes_encoding bin_encoding = bytes_encoding::base64, bool stringify_i64 = false, bool decimal_num = false>
    [[nodiscard]] static mutable_json from_field_value(const value_type& value) {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (std::same_as<t_type, bool>) {
            return mutable_json(value);
        } else if constexpr (is_model_integer<t_type>) {
            if constexpr (stringify_i64 && (std::same_as<t_type, std::int64_t> || std::same_as<t_type, std::uint64_t>)) {
                std::array<char, max_decimal_size> buffer{};
                return mutable_json(format_decimal(buffer, value));
            } else {
                return mutable_json(value);
            }
        } else if constexpr (is_model_floating<t_type>) {
            return mutable_json(value);
        } else if constexpr (is_model_text<t_type>) {
            return mutable_json(value.view());
        } else if constexpr (is_ruvia_bytes<t_type>) {
            std::string encoded;
            append_model_binary(encoded, value.view(), bin_encoding);
            return mutable_json(std::move(encoded));
        } else if constexpr (is_ruvia_enum<t_type>) {
            return mutable_json(require_enum_name(value));
        } else if constexpr (is_ruvia_uuid<t_type>) {
            std::array<char, uuid::text_size> buffer{};
            return mutable_json(value.format_to(buffer));
        } else if constexpr (is_ruvia_decimal<t_type>) {
            std::array<char, decimal::max_text_size> buffer{};
            const auto formatted = value.format_to(buffer);
            if constexpr (decimal_num) {
                return from_raw_number(std::string(formatted));
            } else {
                return mutable_json(formatted);
            }
        } else if constexpr (is_chrono_timestamp<t_type>) {
            std::array<char, rfc3339_utc_max_size> buffer{};
            return mutable_json(format_model_timestamp(value, buffer));
        } else if constexpr (is_civil_date<t_type>) {
            std::array<char, civil_date_wire_size> buffer{};
            format_model_civil_date(value, buffer);
            return mutable_json(std::string_view(buffer.data(), buffer.size()));
        } else if constexpr (is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type>) {
            return mutable_json(value);
        } else if constexpr (is_model<t_type>) {
            mutable_json::object_type members;
            append_model_members(members, value);
            return from_trusted_object(std::move(members));
        } else if constexpr (is_tagged_variant<t_type>) {
            mutable_json::object_type members;
            members.emplace_back(std::string(t_type::discriminator()), mutable_json(value.tag()));
            value.visit([&](const auto& alt) {
                append_model_members(members, alt, json_discriminator{t_type::discriminator(), value.tag()});
            });
            return from_trusted_object(std::move(members));
        } else if constexpr (is_model_sequence<t_type>) {
            mutable_json::array_type items;
            items.reserve(value.size());
            for (const auto& item : value) {
                items.push_back(from_field_value<typename t_type::value_type, bin_encoding>(item));
            }
            return mutable_json(std::move(items));
        } else if constexpr (is_ruvia_map<t_type>) {
            mutable_json::object_type members;
            members.reserve(value.size());
            for (const auto& [k, v] : value) {
                members.emplace_back(std::string(k), from_field_value<typename t_type::mapped_type>(v));
            }
            return from_trusted_object(std::move(members));
        } else {
            static_assert(always_false<t_type>, "unsupported RUVIA_MODEL field type for mutable_json");
        }
    }
};

template <typename model_type>
void mutable_json_access::append_model_members(mutable_json::object_type& out, const model_type& value, std::optional<json_discriminator> discriminator) {
    visit_model_fields(value, [&](const auto&, const auto& slot) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        const auto& field_value = slot.value();
        if constexpr (slot_type::required) {
            if (!field_value && !(slot_type::nullable && slot.is_null())) {
                throw std::logic_error("cannot serialize unset required model field");
            }
        }
        bool emit_value = false;
        if (field_value && !(slot.omit_empty() && is_empty_value(*field_value))) {
            emit_value = true;
        } else if (!field_value && (slot.is_null() || slot.emit_null())) {
            emit_value = false;
        } else {
            return;
        }
        if (discriminator && discriminator->name_ == slot.wire_name()) {
            if (emit_value) {
                const auto& discriminator_value = slot.direct_value();
                if constexpr (is_model_text<typename slot_type::value_type>) {
                    if (discriminator_value.view() == discriminator->tag_) {
                        return;
                    }
                } else if constexpr (is_ruvia_enum<typename slot_type::value_type>) {
                    if (require_enum_name(discriminator_value) == discriminator->tag_) {
                        return;
                    }
                }
            }
            throw std::invalid_argument("model discriminator field does not match the tagged variant");
        }
        if (emit_value) {
            out.emplace_back(
                std::string(slot.wire_name()),
                from_field_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(slot.direct_value()));
        } else {
            out.emplace_back(std::string(slot.wire_name()), mutable_json(nullptr));
        }
    });
}

}  // namespace detail

template <ruvia_model model_type>
mutable_json::mutable_json(const model_type& model) :
    mutable_json([&model] {
        object_type members;
        detail::mutable_json_access::append_model_members(members, model);
        return detail::mutable_json_access::from_trusted_object(std::move(members));
    }()) {}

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

// RFC 7396 JSON Merge Patch.
template <bool object_only, bool target_borrowed, bool patch_borrowed>
[[nodiscard]] basic_json_token<object_only, false> json_merge_patch(const basic_json_token<object_only, target_borrowed>& target, const basic_json_token<object_only, patch_borrowed>& patch, model_parse_options options = {}) {
    return detail::merge_json_documents<basic_json_token<object_only, false>>(detail::json_token_options_access::cursor(target), detail::json_token_options_access::cursor(patch), options);
}

}  // namespace ruvia
