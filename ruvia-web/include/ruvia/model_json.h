#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/fixed_string.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_containers.h"
#include "ruvia/model_schema.h"
#include "ruvia/model_wire_dispatch.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

namespace model {

struct json_member_key_size_sink final {
    std::size_t size_{0};

    constexpr void push_back(char) noexcept {
        ++size_;
    }
    constexpr void append(std::string_view text) noexcept {
        size_ += text.size();
    }
};

template <std::size_t capacity>
struct json_member_key_buffer final {
    std::array<char, capacity> bytes_{};
    std::size_t size_{0};

    constexpr void push_back(char value) noexcept {
        bytes_[size_++] = value;
    }
    constexpr void append(std::string_view text) noexcept {
        for (const char value : text) {
            push_back(value);
        }
    }
};

template <fixed_string wire_name>
[[nodiscard]] consteval std::size_t json_member_key_size() {
    json_member_key_size_sink sink;
    return append_quoted_json_string<json_string_role::member_key>(sink, wire_name.view()) ? sink.size_ : 0;
}

template <fixed_string wire_name>
[[nodiscard]] consteval std::array<char, json_member_key_size<wire_name>()> make_json_member_key() {
    json_member_key_buffer<json_member_key_size<wire_name>()> key;
    (void)append_quoted_json_string<json_string_role::member_key>(key, wire_name.view());
    return key.bytes_;
}

template <fixed_string wire_name>
inline constexpr auto json_member_key_bytes = make_json_member_key<wire_name>();

template <fixed_string wire_name>
[[nodiscard]] constexpr std::string_view json_member_key(bool leading_comma) noexcept {
    const std::string_view key(json_member_key_bytes<wire_name>.data(), json_member_key_bytes<wire_name>.size());
    return leading_comma ? key : key.substr(1);
}

}  // namespace model

template <typename variant_type>
struct variant_discriminator;

template <typename slot_type, typename input_type>
[[nodiscard]] bool parse_json_field_slot(slot_type& slot, model::parse_slot_state& state, input_type& input, std::size_t depth, json_parse_budget& budget) {
    using model::parse_slot_state;
    if (slot.is_present()) {
        state = parse_slot_state::duplicate;
        slot.mark_present_without_value();
        return budget.skip_value(input, depth);
    }
    bool is_null = false;
    if constexpr (std::same_as<input_type, std::string_view>) {
        skip_json_whitespace(input);
        is_null = input.starts_with("null");
    } else {
        is_null = input.kind() == json_node_kind::null;
    }
    if (is_null) {
        if (!budget.consume_scanned_token()) {
            return false;
        }
        if constexpr (std::same_as<input_type, std::string_view>) {
            input.remove_prefix(4);
        }
        if constexpr (slot_type::nullable) {
            slot.mark_null();
            state = parse_slot_state::valid;
            return true;
        }
    } else {
        const auto checkpoint = budget.element_checkpoint();
        bool inner_issue = false;
        auto parsed = parse_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64>(input, depth, budget, &inner_issue);
        if (budget.exhausted()) {
            return false;
        }
        if (inner_issue) {
            // The child consumed its entire value and recorded a more specific diagnostic.
            state = parse_slot_state::element_invalid;
            slot.mark_present_without_value();
            return true;
        }
        if (parsed) {
            state = parse_slot_state::valid;
            slot.emplace_parsed(std::move(*parsed));
            return true;
        }
        budget.restore_elements(checkpoint);
        if (!budget.skip_value(input, depth)) {
            return false;
        }
    }
    state = parse_slot_state::invalid_type;
    slot.mark_present_without_value();
    return true;
}

template <typename model_type, typename reader_type>
[[nodiscard]] bool parse_json_fields(model_type& value, std::size_t depth, json_parse_budget& budget, std::optional<std::string_view> discriminator, const reader_type& read_members) {
    using model::parse_slot_state;
    std::array<parse_slot_state, model::model_access::field_count<model_type>()> states{};
    const auto visit = [&](std::string_view key, auto& input) {
        // Tagged variants have already paid for each key while finding their tag.
        if (!discriminator && !budget.consume_scanned_token()) {
            return false;
        }
        const bool is_discriminator = discriminator == key;
        bool result = true;
        const bool matched = model::visit_model_field_by_wire_name(value, model::model_access::schema<model_type>(), key, result, [&](auto& slot) {
            if (is_discriminator && slot.wire_name() != key) {
                return budget.skip_value(input, depth + 1);
            }
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            using field_type = typename slot_type::value_type;
            auto& state = states[slot_type::index];
            if constexpr (json_object_model<field_type> || is_ruvia_array<field_type> || is_ruvia_boxed_array<field_type> || is_ruvia_map<field_type>) {
                const model::model_path path(budget.path(), slot.wire_name());
                const json_parse_budget::path_scope scope(budget, path);
                return parse_json_field_slot(slot, state, input, depth + 1, budget);
            } else {
                return parse_json_field_slot(slot, state, input, depth + 1, budget);
            }
        });
        if (matched) {
            return result;
        }
        if (!is_discriminator) {
            budget.record_unknown_field(depth, key);
        }
        return budget.skip_value(input, depth + 1);
    };
    if (!read_members(visit)) {
        return false;
    }

    // A later duplicate supersedes an earlier type mismatch. Report in schema order.
    if (std::ranges::any_of(states, [](auto state) {
        return state != parse_slot_state::absent && state != parse_slot_state::valid;
    })) {
        if (!budget.has_issue_sink()) {
            return false;
        }
        visit_model_fields(value, [&](const auto&, const auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            const auto state = states[slot_type::index];
            if (state == parse_slot_state::duplicate) {
                budget.add_issue(model::model_path(budget.path(), slot.wire_name()), "duplicate", "is duplicated");
            } else if (state == parse_slot_state::invalid_type) {
                budget.add_issue(model::model_path(budget.path(), slot.wire_name()), "invalid_type", model::expected_type_name<typename slot_type::value_type, slot_type::binary_encoding>());
            }
        });
    } else if constexpr (model::model_access::has_default<model_type>()) {
        if (!budget.has_recorded_issues() && model_validation_access::structure_valid(value)) {
            visit_model_fields(value, [](const auto&, auto& slot) {
                slot.apply_default();
            });
        }
    }
    return true;
}

template <typename field_type>
    requires is_schema_json_leaf<field_type>
struct json_schema_field_codec<field_type> final {
    template <typename input_type>
    [[nodiscard]] static std::optional<field_type> parse(input_type& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
        if constexpr (is_ruvia_enum<field_type>) {
            return parse_json_string_as(input, budget, json_text_charge::twice, try_parse_enum<field_type>);
        } else if constexpr (is_tagged_variant<field_type>) {
            return variant_discriminator<field_type>::parse(input, depth, budget, element_had_issue);
        } else {
            if constexpr (!std::same_as<input_type, std::string_view>) {
                if (input.kind() != json_node_kind::object) {
                    return std::nullopt;
                }
            }
            auto value = model::model_access::empty<field_type>();
            const auto read_members = [&](const auto& visit) {
                return visit_json_members(input, depth, budget, visit);
            };
            if (!parse_json_fields(value, depth, budget, std::nullopt, read_members)) {
                return std::nullopt;
            }
            return value;
        }
    }
};

template <typename value_type>
    requires contains_schema_json_type<value_type>
struct json_schema_validation_codec<value_type> final {
    [[nodiscard]] static bool valid([[maybe_unused]] const value_type& value) {
        if constexpr (model_validation_access::contains_model<value_type>()) {
            return model_validation_access::value_structure_valid(value) && model_validation_access::value_rules_valid(value);
        } else {
            return true;
        }
    }
};

struct json_discriminator final {
    std::string_view name_;
    std::string_view tag_;
};

struct model_json_access final {
    template <typename model_type, typename output_type>
    static void append(output_type& output, const model_type& model);

    template <typename model_type, typename output_type>
    static void append_members_only(output_type& output, const model_type& model, std::optional<json_discriminator> discriminator = {});
};

template <typename sequence_type, bytes_encoding bin_encoding = bytes_encoding::base64, typename output_type>
void append_json_sequence(output_type& output, const sequence_type& value) {
    if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
        output.begin_array();
        for (const auto& item : value) {
            append_json_value<typename sequence_type::value_type, bin_encoding>(output, item);
        }
        output.end_array();
    } else {
        output.push_back('[');
        bool first = true;
        for (const auto& item : value) {
            if (!first) {
                output.push_back(',');
            }
            first = false;
            append_json_value<typename sequence_type::value_type, bin_encoding>(output, item);
        }
        output.push_back(']');
    }
}

template <typename map_type, typename output_type>
void append_json_map(output_type& output, const map_type& value) {
    if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
        output.begin_object();
        bool first = true;
        for (const auto& entry : value) {
            output.append_dynamic_member_key(!first, entry.key_.view());
            first = false;
            append_json_value(output, entry.value_);
        }
        output.end_object();
    } else {
        output.push_back('{');
        bool first = true;
        for (const auto& entry : value) {
            if (!first) {
                output.push_back(',');
            }
            first = false;
            append_json_string(output, entry.key_.view());
            output.push_back(':');
            append_json_value(output, entry.value_);
        }
        output.push_back('}');
    }
}

template <typename value_type, bytes_encoding bin_encoding, bool stringify_i64, bool decimal_num, typename output_type>
void append_json_value(output_type& output, const value_type& value) {
    using t_type = std::remove_cvref_t<value_type>;
    if constexpr (is_ruvia_bytes<t_type>) {
        if constexpr (std::same_as<output_type, std::string>) {
            append_model_binary(output, value.view(), bin_encoding);
        } else {
            output.append_binary(value.view(), bin_encoding);
        }
    } else if constexpr (is_model<t_type>) {
        model_json_access::append(output, value);
    } else if constexpr (is_tagged_variant<t_type>) {
        value.append_json(output);
    } else if constexpr (is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type>) {
        if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
            output.append_indexed_token(json_token_options_access::storage(value), is_ruvia_json_object<t_type> ? json_node_kind::object : json_node_kind::null);
        } else {
            output.append(value.view());
        }
    } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
        append_json_sequence<t_type, bin_encoding>(output, value);
    } else if constexpr (is_ruvia_map<t_type>) {
        append_json_map(output, value);
    } else {
        append_json_scalar<stringify_i64, decimal_num>(output, value);
    }
}

namespace model {

enum class serialized_field_kind : std::uint8_t {
    value,
    null,
};

template <typename model_type, typename visitor_type>
void visit_serialized_fields(const model_type& value, visitor_type&& visitor, bool already_started = false) {
    bool first = !already_started;
    visit_model_fields(value, [&](const auto&, const auto& slot) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        const auto& field_value = slot.value();
        if constexpr (slot_type::required) {
            if (!field_value && !(slot_type::nullable && slot.is_null())) {
                throw std::logic_error("cannot serialize unset required model field");
            }
        }
        serialized_field_kind kind;
        if (field_value && !(slot.omit_empty() && is_empty_value(*field_value))) {
            kind = serialized_field_kind::value;
        } else if (!field_value && (slot.is_null() || slot.emit_null())) {
            kind = serialized_field_kind::null;
        } else {
            return;
        }
        visitor(slot, kind, !first);
        first = false;
    });
}

}  // namespace model

template <typename model_type, typename output_type>
void model_json_access::append_members_only(output_type& output, const model_type& value, std::optional<json_discriminator> discriminator) {
    model::visit_serialized_fields(value, [&](const auto& slot, auto kind, bool comma) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        if (discriminator && discriminator->name_ == slot.wire_name()) {
            if (kind == model::serialized_field_kind::value) {
                const auto& discriminator_value = slot.direct_value();
                if constexpr (is_ruvia_string<typename slot_type::value_type>) {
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
        if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
            output.append_compiled_member_key(model::json_member_key<slot_type::wire_name_literal>(comma), slot.wire_name());
            if (kind == model::serialized_field_kind::value) {
                append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(output, slot.direct_value());
            } else {
                output.append_null();
            }
        } else {
            output.append(model::json_member_key<slot_type::wire_name_literal>(comma));
            if (kind == model::serialized_field_kind::value) {
                append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(output, slot.direct_value());
            } else {
                output.append(std::string_view("null"));
            }
        }
    }, discriminator.has_value());
}

template <typename model_type, typename output_type>
void model_json_access::append(output_type& output, const model_type& value) {
    if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
        output.begin_object();
        append_members_only(output, value);
        output.end_object();
    } else {
        output.push_back('{');
        append_members_only(output, value);
        output.push_back('}');
    }
}

}  // namespace ruvia::detail

namespace ruvia {

// Internally tagged discriminated union of RUVIA_MODEL types (`{"type":"card", ...}`).
template <fixed_string discriminator_field, typename... case_types>
class tagged_variant final {
    static_assert(sizeof...(case_types) > 0, "tagged_variant requires at least one tagged_case");
    static_assert((detail::is_model<typename case_types::type> && ...), "tagged_case alternatives must be RUVIA_MODEL types");
    static_assert(detail::model::json_member_key_size<discriminator_field>() != 0, "tagged_variant discriminator must be well-formed UTF-8");

    using variant_type = std::variant<typename case_types::type...>;
    static constexpr std::array<std::string_view, sizeof...(case_types)> tags_{case_types::tag.view()...};

    [[nodiscard]] static consteval bool valid_cases() {
        for (const auto t : tags_) {
            if (t.empty() || !is_valid_utf8(t)) {
                return false;
            }
        }
        return detail::fixed_names_distinct(tags_);
    }
    static_assert(valid_cases(), "tagged_variant case tags must be non-empty, well-formed UTF-8, and distinct");

    template <typename target_type>
    [[nodiscard]] static consteval std::size_t case_index_of() {
        constexpr std::size_t matches = (std::size_t{std::is_same_v<target_type, typename case_types::type>} + ... + 0);
        static_assert(matches == 1, "type is not a unique alternative of this tagged_variant");
        std::size_t found = 0;
        std::size_t current = 0;
        ((std::is_same_v<target_type, typename case_types::type> ? (found = current, 0) : (++current, 0)), ...);
        return found;
    }

public:
    tagged_variant() noexcept(std::is_nothrow_default_constructible_v<variant_type>) = default;
    tagged_variant(const tagged_variant&) = delete;
    tagged_variant& operator=(const tagged_variant&) = delete;
    tagged_variant(tagged_variant&&) noexcept = default;

    tagged_variant& operator=(tagged_variant&& other) {
        if (this != &other) {
            detail::model_move_guard::reject_owned(other, this);
            detail::retain_model_text(other);
            tagged_variant moved(std::move(other));
            value_ = std::move(moved.value_);
        }
        return *this;
    }

    template <typename alt_type>
        requires((std::is_same_v<std::remove_cvref_t<alt_type>, typename case_types::type> || ...))
    explicit tagged_variant(alt_type&& alt) :
        value_(std::in_place_index<case_index_of<std::remove_cvref_t<alt_type>>()>, detail::clone_model_value(std::forward<alt_type>(alt))) {}

    [[nodiscard]] tagged_variant clone() const {
        return clone_index(*this);
    }

    [[nodiscard]] std::size_t index() const noexcept {
        return value_.index();
    }

    [[nodiscard]] std::string_view tag() const noexcept {
        return tags_[value_.index()];
    }

    template <typename alt_type>
    [[nodiscard]] bool is() const noexcept {
        return value_.index() == case_index_of<alt_type>();
    }

    template <typename alt_type>
    [[nodiscard]] alt_type* get_if() & noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<case_index_of<alt_type>()>(&value_);
    }
    template <typename alt_type>
    [[nodiscard]] const alt_type* get_if() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::get_if<case_index_of<alt_type>()>(&value_);
    }
    template <typename alt_type>
    const alt_type* get_if() const&& = delete;

    template <typename alt_type>
    [[nodiscard]] alt_type& get() & RUVIA_LIFETIMEBOUND {
        return std::get<case_index_of<alt_type>()>(value_);
    }
    template <typename alt_type>
    [[nodiscard]] const alt_type& get() const& RUVIA_LIFETIMEBOUND {
        return std::get<case_index_of<alt_type>()>(value_);
    }
    template <typename alt_type>
    const alt_type& get() const&& = delete;

    template <typename alt_type, typename... args_type>
    alt_type& emplace(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        if constexpr (sizeof...(args_type) == 1 && (std::same_as<args_type, alt_type> && ...)) {
            (detail::model_move_guard::reject_owned(args, this), ...);
        }
        alt_type staged = detail::make_model_value<alt_type>(std::forward<args_type>(args)...);
        return value_.template emplace<case_index_of<alt_type>()>(std::move(staged));
    }
    template <typename alt_type, typename... args_type>
    alt_type& emplace(args_type&&...) && = delete;

    template <typename visitor_type>
    decltype(auto) visit(visitor_type&& visitor) & {
        return std::visit(std::forward<visitor_type>(visitor), value_);
    }
    template <typename visitor_type>
    decltype(auto) visit(visitor_type&& visitor) const& {
        return std::visit(std::forward<visitor_type>(visitor), value_);
    }
    template <typename visitor_type>
    void visit(visitor_type&&) const&& = delete;

    friend bool operator==(const tagged_variant& left, const tagged_variant& right) = default;

private:
    friend struct detail::model::model_access;
    friend struct detail::variant_discriminator<tagged_variant>;
    friend struct detail::model_move_guard;
    template <typename v_type, bytes_encoding, bool, bool, typename output_type>
    friend void detail::append_json_value(output_type&, const v_type&);

    using first_case_type = std::variant_alternative_t<0, variant_type>;

    [[nodiscard]] static tagged_variant make_empty() noexcept {
        return tagged_variant(empty_tag{}, std::in_place_index<0>, detail::model::model_access::empty<first_case_type>());
    }

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept {
        return visit([address](const auto& alt) {
            return detail::model_move_guard::owns(alt, address);
        });
    }

    template <typename output_type>
    void append_json(output_type& output) const {
        const std::string_view disc_key = detail::model::json_member_key<discriminator_field>(false);
        const auto active_tag = tag();
        if constexpr (std::same_as<output_type, detail::json_indexing_wire_sink>) {
            output.begin_object();
            output.append_compiled_member_key(disc_key, discriminator_field.view());
            output.append_string_value(active_tag);
            visit([&output, active_tag](const auto& alt) {
                detail::model_json_access::append_members_only(output, alt, detail::json_discriminator{discriminator_field.view(), active_tag});
            });
            output.end_object();
        } else {
            output.push_back('{');
            output.append(disc_key);
            append_json_string(output, active_tag);
            visit([&output, active_tag](const auto& alt) {
                detail::model_json_access::append_members_only(output, alt, detail::json_discriminator{discriminator_field.view(), active_tag});
            });
            output.push_back('}');
        }
    }

    template <std::size_t idx = 0>
    [[nodiscard]] static tagged_variant clone_index(const tagged_variant& src) {
        if (src.value_.index() == idx) {
            return tagged_variant(empty_tag{}, std::in_place_index<idx>, detail::clone_model_value(std::get<idx>(src.value_)));
        }
        if constexpr (idx + 1 < sizeof...(case_types)) {
            return clone_index<idx + 1>(src);
        } else {
            std::terminate();
        }
    }

    struct empty_tag final {};
    template <std::size_t idx, typename arg_type>
    tagged_variant(empty_tag, std::in_place_index_t<idx>, arg_type&& arg) noexcept(std::is_nothrow_constructible_v<variant_type, std::in_place_index_t<idx>, arg_type&&>) :
        value_(std::in_place_index<idx>, std::forward<arg_type>(arg)) {}

    variant_type value_{};
};

}  // namespace ruvia

namespace ruvia::detail {

struct scanned_json_member final {
    std::variant<std::string_view, std::string> key_;
    std::string_view raw_value_;

    [[nodiscard]] std::string_view key_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return std::visit([](const auto& key) -> std::string_view {
            return key;
        }, key_);
    }
    std::string_view key_view() const&& = delete;
};

template <fixed_string discriminator, typename... case_types>
struct variant_discriminator<tagged_variant<discriminator, case_types...>> final {
    using tagged_type = tagged_variant<discriminator, case_types...>;
    static constexpr std::string_view name = discriminator.view();

    template <std::size_t idx = 0, typename reader_type>
    [[nodiscard]] static std::optional<tagged_type> parse_case(std::string_view tag, std::size_t depth, json_parse_budget& budget, bool& matched, const reader_type& read_members) {
        if (tag == tagged_type::tags_[idx]) {
            matched = true;
            using alt_type = std::variant_alternative_t<idx, typename tagged_type::variant_type>;
            auto alt = model::model_access::empty<alt_type>();
            if (!parse_json_fields(alt, depth, budget, name, read_members)) {
                return std::nullopt;
            }
            return tagged_type(typename tagged_type::empty_tag{}, std::in_place_index<idx>, std::move(alt));
        }
        if constexpr (idx + 1 < sizeof...(case_types)) {
            return parse_case<idx + 1>(tag, depth, budget, matched, read_members);
        } else {
            return std::nullopt;
        }
    }

    [[nodiscard]] static std::optional<tagged_type> reject(json_parse_budget& budget, bool* element_had_issue, std::string_view code, std::string_view message) {
        if (budget.has_issue_sink()) {
            budget.add_issue(model::model_path(budget.path(), name), code, message);
            if (element_had_issue) {
                *element_had_issue = true;
            }
        }
        return std::nullopt;
    }

    [[nodiscard]] static std::optional<tagged_type> parse(const indexed_json_cursor& cursor, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
        if (cursor.kind() != json_node_kind::object) {
            return std::nullopt;
        }
        const auto member_count = cursor.child_count();
        if (!cursor.has_document() || member_count == 0) {
            return reject(budget, element_had_issue, "required", "is required");
        }
        if (!budget.consume_scanned_tokens(member_count)) {
            return std::nullopt;
        }
        const auto reject_after_values = [&](std::string_view code, std::string_view message) -> std::optional<tagged_type> {
            auto skip_member = [&](std::string_view, indexed_json_cursor child) {
                return budget.skip_value(child, depth + 1);
            };
            const bool skipped = cursor.visit_members(skip_member);
            if (!skipped) {
                return std::nullopt;
            }
            return reject(budget, element_had_issue, code, message);
        };
        const auto match = cursor.find_member(name);
        if (match.status_ == unique_lookup_status::absent) {
            return reject_after_values("required", "is required");
        }
        if (match.status_ == unique_lookup_status::repeated) {
            return reject_after_values("duplicate", "is duplicated");
        }
        if (match.value_.kind() != json_node_kind::string) {
            return reject_after_values("invalid_type", "must be a string");
        }
        bool matched = false;
        auto parsed = parse_json_string_as(match.value_, budget, json_text_charge::once, [&](std::string_view tag) {
            return parse_case(tag, depth, budget, matched, [&](const auto& visit) {
                return visit_json_members(cursor, depth, budget, visit);
            });
        });
        if (budget.exhausted()) {
            return std::nullopt;
        }
        if (!matched) {
            return reject_after_values("one_of", "unknown discriminator tag");
        }
        return parsed;
    }

    [[nodiscard]] static std::optional<tagged_type> parse(std::string_view& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
        if (!consume_json_char(input, '{')) {
            return std::nullopt;
        }
        if (consume_json_char(input, '}')) {
            return reject(budget, element_had_issue, "required", "is required");
        }
        std::string decoded;
        const auto first_key = budget.parse_member_prefix(input, decoded);
        if (!first_key) {
            return std::nullopt;
        }
        const auto read_tail = [&](const auto& visit) {
            while (true) {
                skip_json_whitespace(input);
                if (input.starts_with('}')) {
                    input.remove_prefix(1);
                    return true;
                }
                if (!input.starts_with(',')) {
                    return false;
                }
                input.remove_prefix(1);
                const auto key = budget.parse_member_prefix(input, decoded);
                if (!key || !visit(*key)) {
                    return false;
                }
            }
        };

        // A leading tag selects the schema without staging any members.
        if (json_string_text(*first_key, decoded) == name) {
            skip_json_whitespace(input);
            const auto start = input;
            const auto tag = budget.parse_string(input, decoded);
            bool duplicate = false;
            if (tag) {
                auto raw_tag = start.substr(0, start.size() - input.size());
                const auto read_members = [&](const auto& visit) {
                    const auto count = budget.issue_count();
                    const bool had_issues = budget.has_recorded_issues();
                    bool repeated = false;
                    const auto read_field = [&](const json_string_token& key) {
                        const auto text = json_string_text(key, decoded);
                        if (text == name) {
                            repeated = true;
                            return budget.skip_value(input, depth + 1);
                        }
                        return visit(text, input);
                    };
                    if (!visit(name, raw_tag) || !read_tail(read_field)) {
                        return false;
                    }
                    if (repeated) {
                        // Only a complete object can supersede the provisional field issues.
                        duplicate = true;
                        budget.restore_issues(count, had_issues);
                    }
                    return !repeated;
                };
                bool matched = false;
                auto parsed = parse_case(json_string_text(*tag, decoded), depth, budget, matched, read_members);
                if (duplicate) {
                    return reject(budget, element_had_issue, "duplicate", "is duplicated");
                }
                if (matched) {
                    return parsed;
                }
            } else if (budget.exhausted() || !budget.skip_value(input, depth + 1)) {
                return std::nullopt;
            }
            if (!read_tail([&](const json_string_token& key) {
                duplicate = duplicate || json_string_text(key, decoded) == name;
                return budget.skip_value(input, depth + 1);
            })) {
                return std::nullopt;
            }
            if (duplicate) {
                return reject(budget, element_had_issue, "duplicate", "is duplicated");
            }
            if (!tag) {
                return reject(budget, element_had_issue, "invalid_type", "must be a string");
            }
            return reject(budget, element_had_issue, "one_of", "unknown discriminator tag");
        }

        // A late tag needs bounded staging. Replay only the values, not the keys.
        const auto checkpoint = budget.element_checkpoint();
        std::vector<scanned_json_member> members;
        std::size_t tag_count = 0;
        std::string_view raw_tag;
        const auto stage = [&](const json_string_token& key) {
            skip_json_whitespace(input);
            const auto start = input;
            if (!budget.skip_value(input, depth + 1) || !reserve_json_entries(members, 1, budget)) {
                return false;
            }
            const auto raw = start.substr(0, start.size() - input.size());
            if (json_string_text(key, decoded) == name) {
                ++tag_count;
                raw_tag = raw;
            }
            if (key.encoding() == json_string_encoding::escaped) {
                members.emplace_back(std::move(decoded), raw);
                decoded.clear();
            } else {
                members.emplace_back(key.raw(), raw);
            }
            return true;
        };
        if (!stage(*first_key) || !read_tail(stage)) {
            return std::nullopt;
        }
        if (tag_count == 0) {
            return reject(budget, element_had_issue, "required", "is required");
        }
        if (tag_count > 1) {
            return reject(budget, element_had_issue, "duplicate", "is duplicated");
        }
        const auto tag = budget.parse_string(raw_tag, decoded);
        if (budget.exhausted()) {
            return std::nullopt;
        }
        if (!tag) {
            return reject(budget, element_had_issue, "invalid_type", "must be a string");
        }
        budget.restore_elements(checkpoint);
        bool matched = false;
        auto parsed = parse_case(json_string_text(*tag, decoded), depth, budget, matched, [&](const auto& visit) {
            for (const auto& member : members) {
                auto child = member.raw_value_;
                if (!visit(member.key_view(), child)) {
                    return false;
                }
            }
            return true;
        });
        if (!matched) {
            return reject(budget, element_had_issue, "one_of", "unknown discriminator tag");
        }
        return parsed;
    }
};

struct json_parse_policy final {
    json_parse_budget::unknown_field_filter_type ignore_top_level_unknown_{nullptr};
    bool expect_object_{false};
};

// The caller validated the initial quotas. A nested token's remaining
// allowance can legitimately be zero and must not be reset or revalidated.
template <model_field_type t_type, typename input_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_json_with_budget(const input_type& body, model_parse_options options, json_parse_policy policy = {}) {
    std::vector<validation_issue> issues;
    bool had_recorded_issues = false;
    json_parse_budget budget(json_parse_budget::remaining_budget_tag{}, options, &issues);
    budget.set_ignore_top_level_unknown(policy.ignore_top_level_unknown_);
    auto parsed_value = parse_complete_json_value<t_type>(body, budget, had_recorded_issues);
    if (!parsed_value) {
        if (had_recorded_issues) {
            return tl::unexpected(make_model_validation_error(false, std::move(issues)));
        }
        const bool object = is_ruvia_json_object<t_type> || policy.expect_object_;
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, object ? "invalid JSON object" : "invalid JSON value"));
    }
    return finish_model_parse(std::move(*parsed_value), std::move(issues), had_recorded_issues);
}

}  // namespace ruvia::detail

namespace ruvia {

template <model_field_type t_type>
inline void append_json(std::string& output, const t_type& value) {
    detail::append_json_value(output, value);
}

template <model_field_type t_type>
[[nodiscard]] inline std::string to_json(const t_type& value) {
    detail::json_wire_sink sink;
    detail::append_json_value(sink, value);
    return std::move(sink).finish();
}

template <model_field_type t_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_json(std::string_view body, model_parse_options options = {}) {
    detail::validate_model_parse_options(options);
    return detail::parse_json_with_budget<t_type>(body, options);
}

template <typename model_type, typename token_type>
    requires((ruvia_model<model_type> || ruvia_tagged_variant<model_type>) && (std::same_as<token_type, json_value> || std::same_as<token_type, json_object>))
[[nodiscard]] tl::expected<model_type, model_parse_error> from_json(const token_type& value) {
    return detail::parse_json_with_budget<model_type>(detail::json_token_options_access::cursor(value), detail::json_token_options_access::effective_options(value));
}

template <typename model_type, typename token_type>
    requires((ruvia_model<model_type> || ruvia_tagged_variant<model_type>) && (std::same_as<token_type, json_value> || std::same_as<token_type, json_object>))
[[nodiscard]] tl::expected<model_type, model_parse_error> from_json(const token_type& value, model_parse_options options) {
    detail::validate_model_parse_options(options);
    return detail::parse_json_with_budget<model_type>(detail::json_token_options_access::cursor(value), detail::json_token_options_access::tighten(options, detail::json_token_options_access::effective_options(value)));
}

template <typename t_type>
    requires(model_field_type<t_type> && !std::same_as<t_type, json_value> && !std::same_as<t_type, json_object>)
struct json_model_codec<t_type> final {
    [[nodiscard]] static std::string serialize(const t_type& value) {
        return to_json(value);
    }
    [[nodiscard]] static tl::expected<t_type, model_parse_error> parse(std::string_view text) {
        return parse_json<t_type>(text);
    }
};

}  // namespace ruvia
