#include "ruvia/json_builder.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"

namespace ruvia {
namespace {

using detail::indexed_json_cursor;

// Materialization preserves repeated names. Only an explicit mutation may
// collapse them. Compare against the first retained key, since the argument
// itself can be a view into a member that moves during compaction.
[[nodiscard]] auto unique_mutation_slot(mutable_json::object_type& members, std::string_view key) {
    const auto first = std::ranges::find(members, key, &mutable_json::member_type::first);
    if (first != members.end()) {
        const auto duplicates = std::ranges::remove(first + 1, members.end(), first->first, &mutable_json::member_type::first);
        members.erase(duplicates.begin(), duplicates.end());
    }
    return first;
}

template <typename token_type>
[[nodiscard]] token_type parse_output(std::string&& wire, model_parse_options options) {
    auto parsed = token_type::parse(std::move(wire), options);
    if (!parsed) {
        throw std::runtime_error(std::string(parsed.error().message()));
    }
    return std::move(*parsed);
}

// Only descend into objects that actually change. All other subtrees are
// copied straight from the index, including their number and string tokens.
void append_merge_patch(std::string& output, indexed_json_cursor target, indexed_json_cursor patch, std::size_t max_bytes) {
    const auto require_space = [&](std::size_t bytes) {
        if (output.size() > max_bytes || bytes > max_bytes - output.size()) {
            throw std::runtime_error("JSON merge result exceeds representation limit");
        }
    };
    const auto append_token = [&](indexed_json_cursor value) {
        const auto text = value.view();
        require_space(text.size());
        output.append(text);
    };
    if (patch.kind() != json_node_kind::object) {
        append_token(patch);
        return;
    }
    const bool merge_existing = target.kind() == json_node_kind::object;
    if (patch.child_count() == 0) {
        append_token(merge_existing ? target : patch);
        return;
    }
    if (patch.has_duplicate_members()) {
        throw std::runtime_error("ambiguous JSON merge patch member");
    }

    output.push_back('{');
    bool first = true;
    const auto append_key = [&](std::string_view key) {
        require_space(key.size());
        if (!first) {
            output.push_back(',');
        }
        first = false;
        append_json_string(output, key);
        output.push_back(':');
    };
    if (merge_existing) {
        const auto update = [&](std::string_view key, indexed_json_cursor value) {
            const auto change = patch.find_member(key);
            if (change.status_ == unique_lookup_status::absent) {
                append_key(key);
                append_token(value);
            } else if (target.find_member(key).status_ == unique_lookup_status::repeated) {
                throw std::runtime_error("ambiguous JSON merge target member");
            } else if (change.value_.kind() != json_node_kind::null) {
                append_key(key);
                append_merge_patch(output, value, change.value_, max_bytes);
            }
            return true;
        };
        (void)target.visit_members(update);
    }
    const auto insert = [&](std::string_view key, indexed_json_cursor value) {
        if (value.kind() != json_node_kind::null && (!merge_existing || target.find_member(key).status_ == unique_lookup_status::absent)) {
            append_key(key);
            append_merge_patch(output, {}, value, max_bytes);
        }
        return true;
    };
    (void)patch.visit_members(insert);
    output.push_back('}');
}

}  // namespace

namespace detail {

template <typename token_type>
[[nodiscard]] token_type merge_json_documents(indexed_json_cursor source, indexed_json_cursor changes, model_parse_options options) {
    json_parse_budget budget(options);
    if (changes.kind() != json_node_kind::object || changes.child_count() == 0) {
        // A replacement or no-op already has a complete index. Copy it under
        // the output budget instead of cloning the source's policy as well.
        const auto& result = changes.kind() == json_node_kind::object && source.kind() == json_node_kind::object ? source : changes;
        auto owned = detail::parse_dynamic_json_token<token_type>(result, 0, budget);
        if (!owned) {
            throw std::runtime_error("JSON merge result violates parse options");
        }
        return std::move(*owned);
    }
    std::string output;
    append_merge_patch(output, source, changes, options.max_representation_bytes_);
    return parse_output<token_type>(std::move(output), options);
}

template json_value merge_json_documents<json_value>(indexed_json_cursor, indexed_json_cursor, model_parse_options);
template json_object merge_json_documents<json_object>(indexed_json_cursor, indexed_json_cursor, model_parse_options);

}  // namespace detail

mutable_json::mutable_json(double value) :
    storage_(std::isfinite(value) ? value : throw std::invalid_argument("mutable_json floating-point value must be finite")) {}

mutable_json::mutable_json(float value) :
    mutable_json(static_cast<double>(value)) {}

mutable_json::mutable_json(std::string value) :
    storage_([&value]() -> std::string {
        if (!is_valid_utf8(value)) {
            throw std::invalid_argument("mutable_json string must be valid UTF-8");
        }
        return std::move(value);
    }()) {}

mutable_json::mutable_json(std::string_view value) :
    storage_([value]() -> std::string {
        if (!is_valid_utf8(value)) {
            throw std::invalid_argument("mutable_json string must be valid UTF-8");
        }
        return std::string(value);
    }()) {}

mutable_json::mutable_json(const char* value) :
    mutable_json(value != nullptr ? std::string_view(value) : throw std::invalid_argument("mutable_json string pointer must not be null")) {}

mutable_json::mutable_json(object_type members) :
    storage_([&members]() -> object_type {
        for (const auto& entry : members) {
            if (!is_valid_utf8(entry.first)) {
                throw std::invalid_argument("mutable_json object key must be valid UTF-8");
            }
        }
        return std::move(members);
    }()) {}

mutable_json mutable_json::materialize(indexed_json_cursor cursor) {
    const auto kind = cursor.kind();
    if (kind == json_node_kind::array) {
        array_type items;
        const auto count = cursor.child_count();
        items.reserve(count);
        for (std::uint32_t i = 0; i < count; ++i) {
            items.push_back(materialize(cursor.array_element(i)));
        }
        return mutable_json(std::move(items));
    }
    if (kind == json_node_kind::object) {
        object_type members;
        members.reserve(cursor.child_count());
        const auto add = [&](std::string_view key, indexed_json_cursor child) {
            members.emplace_back(key, materialize(child));
            return true;
        };
        (void)cursor.visit_members(add);
        return mutable_json(trusted_object_tag{}, std::move(members));
    }
    return mutable_json(raw_token{std::string(cursor.view()), kind});
}

json_node_kind mutable_json::kind() const noexcept {
    if (std::holds_alternative<std::nullptr_t>(storage_)) {
        return json_node_kind::null;
    }
    if (std::holds_alternative<bool>(storage_)) {
        return json_node_kind::boolean;
    }
    if (std::holds_alternative<std::int64_t>(storage_) || std::holds_alternative<std::uint64_t>(storage_) || std::holds_alternative<double>(storage_)) {
        return json_node_kind::number;
    }
    if (std::holds_alternative<std::string>(storage_)) {
        return json_node_kind::string;
    }
    if (std::holds_alternative<array_type>(storage_)) {
        return json_node_kind::array;
    }
    if (std::holds_alternative<object_type>(storage_)) {
        return json_node_kind::object;
    }
    const auto& raw = std::get<raw_token>(storage_);
    return raw.text_.empty() ? json_node_kind::null : raw.kind_;
}

mutable_json::object_type& mutable_json::as_object() & {
    auto* members = std::get_if<object_type>(&storage_);
    if (members == nullptr) {
        throw std::logic_error("mutable_json value is not a mutable object");
    }
    return *members;
}

const mutable_json::object_type& mutable_json::as_object() const& {
    const auto* members = std::get_if<object_type>(&storage_);
    if (members == nullptr) {
        throw std::logic_error("mutable_json value is not a mutable object");
    }
    return *members;
}

mutable_json::array_type& mutable_json::as_array() & {
    auto* items = std::get_if<array_type>(&storage_);
    if (items == nullptr) {
        throw std::logic_error("mutable_json value is not a mutable array");
    }
    return *items;
}

const mutable_json::array_type& mutable_json::as_array() const& {
    const auto* items = std::get_if<array_type>(&storage_);
    if (items == nullptr) {
        throw std::logic_error("mutable_json value is not a mutable array");
    }
    return *items;
}

mutable_json& mutable_json::set(std::string_view key, mutable_json value) & {
    if (!is_valid_utf8(key)) {
        throw std::invalid_argument("mutable_json object key must be valid UTF-8");
    }
    auto& members = as_object();
    const auto entry = unique_mutation_slot(members, key);
    if (entry != members.end()) {
        entry->second = std::move(value);
    } else {
        members.emplace_back(std::string(key), std::move(value));
    }
    return *this;
}

bool mutable_json::erase(std::string_view key) & {
    auto& members = as_object();
    const auto it = unique_mutation_slot(members, key);
    if (it == members.end()) {
        return false;
    }
    members.erase(it);
    return true;
}

bool mutable_json::contains(std::string_view key) const noexcept {
    return find(key) != nullptr;
}

mutable_json* mutable_json::find(std::string_view key) & noexcept {
    auto* members = std::get_if<object_type>(&storage_);
    if (members == nullptr) {
        return nullptr;
    }
    for (auto& entry : *members) {
        if (entry.first == key) {
            return &entry.second;
        }
    }
    return nullptr;
}

const mutable_json* mutable_json::find(std::string_view key) const& noexcept {
    const auto* members = std::get_if<object_type>(&storage_);
    if (members == nullptr) {
        return nullptr;
    }
    for (const auto& entry : *members) {
        if (entry.first == key) {
            return &entry.second;
        }
    }
    return nullptr;
}

mutable_json& mutable_json::push_back(mutable_json value) & {
    as_array().push_back(std::move(value));
    return *this;
}

void mutable_json::append_to(std::string& output) const {
    if (std::holds_alternative<std::nullptr_t>(storage_)) {
        output.append("null");
        return;
    }
    if (const auto* b = std::get_if<bool>(&storage_)) {
        detail::append_json_scalar(output, *b);
        return;
    }
    if (const auto* i = std::get_if<std::int64_t>(&storage_)) {
        detail::append_json_scalar(output, *i);
        return;
    }
    if (const auto* u = std::get_if<std::uint64_t>(&storage_)) {
        detail::append_json_scalar(output, *u);
        return;
    }
    if (const auto* d = std::get_if<double>(&storage_)) {
        detail::append_json_scalar(output, *d);
        return;
    }
    if (const auto* s = std::get_if<std::string>(&storage_)) {
        append_json_string(output, *s);
        return;
    }
    if (const auto* raw = std::get_if<raw_token>(&storage_)) {
        output.append(raw->text_.empty() ? std::string_view("null") : std::string_view(raw->text_));
        return;
    }
    if (const auto* items = std::get_if<array_type>(&storage_)) {
        output.push_back('[');
        for (std::size_t i = 0; i < items->size(); ++i) {
            if (i != 0) {
                output.push_back(',');
            }
            (*items)[i].append_to(output);
        }
        output.push_back(']');
        return;
    }
    const auto& members = std::get<object_type>(storage_);
    output.push_back('{');
    for (std::size_t i = 0; i < members.size(); ++i) {
        if (i != 0) {
            output.push_back(',');
        }
        append_json_string(output, members[i].first);
        output.push_back(':');
        members[i].second.append_to(output);
    }
    output.push_back('}');
}

std::string mutable_json::to_json_string() const {
    std::string output;
    append_to(output);
    return output;
}

json_value mutable_json::to_json_value(model_parse_options options) const {
    return parse_output<json_value>(to_json_string(), options);
}

json_object mutable_json::to_json_object(model_parse_options options) const {
    if (kind() != json_node_kind::object) {
        throw std::logic_error("mutable_json value is not a JSON object");
    }
    return parse_output<json_object>(to_json_string(), options);
}

}  // namespace ruvia
