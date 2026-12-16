#include "ruvia/http_structured_field.h"

#include <algorithm>
#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace ruvia {

std::string_view http_structured_item::text() const& noexcept {
    if (const auto* value = std::get_if<token_value>(&value_)) {
        return value->value_;
    }
    if (const auto* value = std::get_if<borrowed_string_value>(&value_)) {
        return value->value_;
    }
    if (const auto* value = std::get_if<owned_string_value>(&value_)) {
        return value->value_;
    }
    if (const auto* value = std::get_if<borrowed_display_value>(&value_)) {
        return value->value_;
    }
    if (const auto* value = std::get_if<owned_display_value>(&value_)) {
        return value->value_;
    }
    return {};
}

std::string http_structured_item::take_text() && {
    if (auto* value = std::get_if<owned_string_value>(&value_)) {
        auto result = std::move(value->value_);
        value_.emplace<borrowed_string_value>();
        return result;
    }
    if (auto* value = std::get_if<owned_display_value>(&value_)) {
        auto result = std::move(value->value_);
        value_.emplace<borrowed_display_value>();
        return result;
    }
    if (auto* value = std::get_if<token_value>(&value_)) {
        std::string copied(value->value_);
        value->value_ = {};
        return copied;
    }
    if (auto* value = std::get_if<borrowed_string_value>(&value_)) {
        std::string copied(value->value_);
        value->value_ = {};
        value->has_escapes_ = false;
        return copied;
    }
    if (auto* value = std::get_if<borrowed_display_value>(&value_)) {
        std::string copied(value->value_);
        value->value_ = {};
        return copied;
    }
    return {};
}

std::string_view http_structured_item::unescape(std::string& storage) const& {
    const auto raw = text();
    if (!has_escapes()) {
        return raw;
    }
    const auto unescape_into = [](std::string_view source, std::string& target) {
        target.clear();
        target.reserve(source.size());
        std::size_t cursor = 0;
        while (cursor < source.size()) {
            const auto slash = source.find('\\', cursor);
            if (slash == std::string_view::npos) {
                target.append(source.substr(cursor));
                break;
            }
            target.append(source.substr(cursor, slash - cursor));
            if (slash + 1 < source.size()) {
                target.push_back(source[slash + 1]);
                cursor = slash + 2;
            } else {
                target.push_back('\\');
                cursor = slash + 1;
            }
        }
    };
    const char* const storage_begin = storage.data();
    const char* const storage_end = storage_begin + storage.size();
    const bool aliased = !raw.empty() && !std::less<const char*>{}(raw.data(), storage_begin) && std::less<const char*>{}(raw.data(), storage_end);
    if (aliased) {
        std::string unescaped;
        unescape_into(raw, unescaped);
        storage = std::move(unescaped);
    } else {
        unescape_into(raw, storage);
    }
    return storage;
}

std::string http_structured_item::unescaped_string() const {
    if (!has_escapes()) {
        return std::string(text());
    }
    std::string storage;
    (void)unescape(storage);
    return storage;
}

byte_view http_structured_item::bytes() const& noexcept {
    if (const auto* value = std::get_if<std::vector<std::byte>>(&value_)) {
        return byte_view(*value);
    }
    return {};
}

std::vector<std::byte> http_structured_item::take_bytes() && noexcept {
    if (auto* value = std::get_if<std::vector<std::byte>>(&value_)) {
        return std::exchange(*value, {});
    }
    return {};
}

bool operator==(const http_structured_item& lhs, const http_structured_item& rhs) noexcept {
    const auto k = lhs.kind();
    if (k != rhs.kind()) {
        return false;
    }
    switch (k) {
        case http_structured_item::kind_type::other:
        case http_structured_item::kind_type::inner_list:
            return true;
        case http_structured_item::kind_type::integer:
            return lhs.integer() == rhs.integer();
        case http_structured_item::kind_type::decimal:
            return lhs.decimal() == rhs.decimal();
        case http_structured_item::kind_type::boolean:
            return lhs.boolean() == rhs.boolean();
        case http_structured_item::kind_type::date:
            return lhs.date() == rhs.date();
        case http_structured_item::kind_type::token:
        case http_structured_item::kind_type::display_string:
            return lhs.text() == rhs.text();
        case http_structured_item::kind_type::string:
            return lhs.text() == rhs.text() && lhs.has_escapes() == rhs.has_escapes();
        case http_structured_item::kind_type::byte_sequence:
            return std::ranges::equal(lhs.bytes(), rhs.bytes());
    }
    return false;
}

}  // namespace ruvia
