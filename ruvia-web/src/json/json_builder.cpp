#include "ruvia/json_builder.h"

#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/utf8.h"

namespace ruvia {
namespace {

using detail::indexed_json_cursor;

template <typename token_type>
[[nodiscard]] token_type parse_output(std::string&& wire, json_parse_options options) {
    auto parsed = token_type::parse(std::move(wire), options);
    if (!parsed) {
        throw std::runtime_error(std::string(parsed.error().message()));
    }
    return std::move(*parsed);
}

// Charge the emitted bytes, including punctuation and expanded key escapes.
struct merge_output final {
    std::string& wire_;
    std::size_t limit_;

    void require_space(std::size_t bytes) const {
        if (bytes > limit_ - wire_.size()) {
            throw std::runtime_error("JSON merge result exceeds representation limit");
        }
    }

    void append(std::string_view text) {
        require_space(text.size());
        wire_.append(text);
    }

    void push_back(char ch) {
        require_space(1);
        wire_.push_back(ch);
    }
};

// Only descend into objects that actually change. All other subtrees are
// copied straight from the index, including their number and string tokens.
void append_merge_patch(merge_output& output, indexed_json_cursor target, indexed_json_cursor patch) {
    if (patch.kind() != json_node_kind::object) {
        output.append(patch.view());
        return;
    }
    const bool merge_existing = target.kind() == json_node_kind::object;
    if (patch.child_count() == 0) {
        output.append((merge_existing ? target : patch).view());
        return;
    }
    if (patch.has_duplicate_members()) {
        throw std::runtime_error("ambiguous JSON merge patch member");
    }

    output.push_back('{');
    bool first = true;
    const auto append_key = [&](std::string_view key) {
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
                output.append(value.view());
            } else if (target.find_member(key).status_ == unique_lookup_status::repeated) {
                throw std::runtime_error("ambiguous JSON merge target member");
            } else if (change.value_.kind() != json_node_kind::null) {
                append_key(key);
                append_merge_patch(output, value, change.value_);
            }
            return true;
        };
        (void)target.visit_members(update);
    }
    const auto insert = [&](std::string_view key, indexed_json_cursor value) {
        if (value.kind() != json_node_kind::null && (!merge_existing || target.find_member(key).status_ == unique_lookup_status::absent)) {
            append_key(key);
            append_merge_patch(output, {}, value);
        }
        return true;
    };
    (void)patch.visit_members(insert);
    output.push_back('}');
}

}  // namespace

namespace detail {

template <typename token_type>
[[nodiscard]] token_type merge_json_documents(indexed_json_cursor source, indexed_json_cursor changes, json_parse_options options) {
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
    merge_output sink{output, options.limits_.max_representation_bytes_};
    append_merge_patch(sink, source, changes);
    return parse_output<token_type>(std::move(output), options);
}

template json_value merge_json_documents<json_value>(indexed_json_cursor, indexed_json_cursor, json_parse_options);
template json_object merge_json_documents<json_object>(indexed_json_cursor, indexed_json_cursor, json_parse_options);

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
    storage_([&members]() -> std::unique_ptr<object_type> {
        for (const auto& entry : members) {
            if (!is_valid_utf8(entry.key_.view())) {
                throw std::invalid_argument("mutable_json object key must be valid UTF-8");
            }
        }
        return std::make_unique<object_type>(std::move(members));
    }()) {}

mutable_json::mutable_json(trusted_object_tag, std::unique_ptr<object_type> members) noexcept :
    storage_(std::move(members)) {}

mutable_json::mutable_json(mutable_json&& other) noexcept :
    storage_(std::move(other.storage_)) {
    other.storage_.emplace<std::nullptr_t>(nullptr);
}

mutable_json& mutable_json::operator=(mutable_json&& other) {
    if (this != &other) {
        detail::model_move_guard::reject_owned(other, this);
        // Detach a descendant before replacing the tree that owns it.
        mutable_json incoming(std::move(other));
        storage_ = std::move(incoming.storage_);
    }
    return *this;
}

mutable_json::~mutable_json() noexcept = default;

mutable_json mutable_json::clone() const {
    if (std::holds_alternative<std::nullptr_t>(storage_)) {
        return mutable_json(nullptr);
    }
    if (const auto* b = std::get_if<bool>(&storage_)) {
        return mutable_json(*b);
    }
    if (const auto* i = std::get_if<std::int64_t>(&storage_)) {
        return mutable_json(*i);
    }
    if (const auto* u = std::get_if<std::uint64_t>(&storage_)) {
        return mutable_json(*u);
    }
    if (const auto* d = std::get_if<double>(&storage_)) {
        return mutable_json(*d);
    }
    if (const auto* s = std::get_if<std::string>(&storage_)) {
        return mutable_json(*s);
    }
    if (const auto* raw = std::get_if<raw_token>(&storage_)) {
        return mutable_json(*raw);
    }
    if (const auto* items = std::get_if<array_type>(&storage_)) {
        array_type copy;
        copy.reserve(items->size());
        for (const auto& item : *items) {
            copy.push_back(item.clone());
        }
        return mutable_json(std::move(copy));
    }
    const auto& members = std::get<std::unique_ptr<object_type>>(storage_);
    return mutable_json(trusted_object_tag{}, std::make_unique<object_type>(members->clone()));
}

mutable_json mutable_json::object() {
    return mutable_json(trusted_object_tag{}, std::make_unique<object_type>());
}

bool mutable_json::owns_model_address(const void* address) const noexcept {
    if (const auto* items = std::get_if<array_type>(&storage_)) {
        return detail::model_move_guard::owns(*items, address);
    }
    if (const auto* members = std::get_if<std::unique_ptr<object_type>>(&storage_)) {
        return detail::address_within_range(address, members->get(), sizeof(object_type)) || detail::model_move_guard::owns(**members, address);
    }
    return false;
}

mutable_json mutable_json::materialize(indexed_json_cursor cursor) {
    const auto kind = cursor.kind();
    if (kind == json_node_kind::null) {
        return mutable_json(nullptr);
    }
    if (kind == json_node_kind::boolean) {
        return mutable_json(cursor.read_bool().value_or(false));
    }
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
        auto members = std::make_unique<object_type>();
        members->reserve(cursor.child_count());
        const auto add = [&](std::string_view key, indexed_json_cursor child) {
            members->insert_or_assign(key, materialize(child));
            return true;
        };
        (void)cursor.visit_members(add);
        return mutable_json(trusted_object_tag{}, std::move(members));
    }
    if (kind == json_node_kind::number) {
        const auto num = cursor.read_number();
        return mutable_json(raw_token{std::string(cursor.view()), kind, num && num->nonzero_significand_ ? 1U : 0U});
    }
    return mutable_json(raw_token{std::string(cursor.view()), kind, cursor.string_escape_overhead()});
}

mutable_json mutable_json::materialize_storage(const detail::json_token_storage& storage) {
    return materialize(storage.cursor(json_node_kind::object));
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
    if (std::holds_alternative<std::unique_ptr<object_type>>(storage_)) {
        return json_node_kind::object;
    }
    const auto& raw = std::get<raw_token>(storage_);
    return raw.text_.empty() ? json_node_kind::null : raw.kind_;
}

mutable_json::object_type& mutable_json::as_object() & {
    auto* members = std::get_if<std::unique_ptr<object_type>>(&storage_);
    if (members == nullptr) {
        throw std::logic_error("mutable_json value is not a mutable object");
    }
    return **members;
}

const mutable_json::object_type& mutable_json::as_object() const& {
    const auto* members = std::get_if<std::unique_ptr<object_type>>(&storage_);
    if (members == nullptr) {
        throw std::logic_error("mutable_json value is not a mutable object");
    }
    return **members;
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

mutable_json& mutable_json::set(std::string_view key, mutable_json&& value) & {
    if (!is_valid_utf8(key)) {
        throw std::invalid_argument("mutable_json object key must be valid UTF-8");
    }
    as_object().insert_or_assign(key, std::move(value));
    return *this;
}

bool mutable_json::erase(std::string_view key) & {
    return as_object().erase(key);
}

bool mutable_json::contains(std::string_view key) const noexcept {
    const auto* members = std::get_if<std::unique_ptr<object_type>>(&storage_);
    return members != nullptr && (*members)->contains(key);
}

mutable_json* mutable_json::find(std::string_view key) & noexcept {
    auto* members = std::get_if<std::unique_ptr<object_type>>(&storage_);
    return members != nullptr ? (*members)->find(key) : nullptr;
}

const mutable_json* mutable_json::find(std::string_view key) const& noexcept {
    const auto* members = std::get_if<std::unique_ptr<object_type>>(&storage_);
    return members != nullptr ? (*members)->find(key) : nullptr;
}

mutable_json& mutable_json::push_back(mutable_json&& value) & {
    auto& items = as_array();
    items.emplace_back(detail::prepare_model_element<mutable_json>(items, std::move(value)));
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
    const auto& members = *std::get<std::unique_ptr<object_type>>(storage_);
    output.push_back('{');
    bool first = true;
    for (const auto& entry : members) {
        if (!first) {
            output.push_back(',');
        }
        first = false;
        append_json_string(output, entry.key_.view());
        output.push_back(':');
        entry.value_.append_to(output);
    }
    output.push_back('}');
}

void mutable_json::append_to_sink(detail::json_indexing_wire_sink& sink) const {
    if (std::holds_alternative<std::nullptr_t>(storage_)) {
        sink.append_null();
        return;
    }
    if (const auto* b = std::get_if<bool>(&storage_)) {
        sink.append_boolean(*b);
        return;
    }
    if (const auto* i = std::get_if<std::int64_t>(&storage_)) {
        sink.append_integer_value<false>(*i);
        return;
    }
    if (const auto* u = std::get_if<std::uint64_t>(&storage_)) {
        sink.append_integer_value<false>(*u);
        return;
    }
    if (const auto* d = std::get_if<double>(&storage_)) {
        sink.append_floating_value(*d, "JSON number cannot be formatted");
        return;
    }
    if (const auto* s = std::get_if<std::string>(&storage_)) {
        sink.append_string_value(*s);
        return;
    }
    if (const auto* raw = std::get_if<raw_token>(&storage_)) {
        if (raw->text_.empty() || raw->kind_ == json_node_kind::null) {
            sink.append_null();
        } else if (raw->kind_ == json_node_kind::number) {
            sink.append_literal_number_token(raw->text_, raw->payload_ != 0);
        } else if (raw->kind_ == json_node_kind::string) {
            sink.append_raw_string_token(raw->text_, raw->payload_);
        } else if (raw->kind_ == json_node_kind::boolean) {
            sink.append_boolean(raw->text_ == "true");
        } else {
            sink.append_null();
        }
        return;
    }
    if (const auto* items = std::get_if<array_type>(&storage_)) {
        sink.begin_array();
        for (const auto& item : *items) {
            item.append_to_sink(sink);
        }
        sink.end_array();
        return;
    }
    const auto& members = *std::get<std::unique_ptr<object_type>>(storage_);
    sink.begin_object();
    bool first = true;
    for (const auto& entry : members) {
        sink.append_dynamic_member_key(!first, entry.key_.view());
        first = false;
        entry.value_.append_to_sink(sink);
    }
    sink.end_object();
}

std::string mutable_json::to_json_string() const {
    std::string output;
    append_to(output);
    return output;
}

json_value mutable_json::to_json_value() const {
    detail::json_indexing_wire_sink sink;
    append_to_sink(sink);
    return detail::json_token_options_access::from_storage<json_value>(std::move(sink).finish());
}

json_object mutable_json::to_json_object() const {
    if (kind() != json_node_kind::object) {
        throw std::logic_error("mutable_json value is not a JSON object");
    }
    detail::json_indexing_wire_sink sink;
    append_to_sink(sink);
    return detail::json_token_options_access::from_storage<json_object>(std::move(sink).finish());
}

}  // namespace ruvia
