#pragma once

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

#include "ruvia/borrowed_text.h"
#include "ruvia/fixed_string.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_schema.h"
#include "ruvia/model_value.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

template <typename variant_type>
[[nodiscard]] std::optional<variant_type> parse_json_tagged_variant(std::string_view& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue);

template <typename variant_type>
[[nodiscard]] std::optional<variant_type> decode_indexed_json_tagged_variant(const indexed_json_cursor& cursor, std::size_t depth, json_parse_budget& budget, bool* element_had_issue);

struct model_parse_access final {
    template <typename model_type>
    using json_parse_states = std::array<model::parse_slot_state, model::model_access::field_count<model_type>()>;

    template <typename model_type>
    [[nodiscard]] static std::optional<model_type> parse_value(std::string_view& input, std::size_t depth, json_parse_budget& budget, std::optional<std::string_view> discriminator = {}) {
        if (depth > max_json_depth) {
            return std::nullopt;
        }
        auto value = model::model_access::empty<model_type>();
        if (!materialize_json(value, input, depth, budget, discriminator)) {
            return std::nullopt;
        }
        return value;
    }

    template <typename model_type>
    [[nodiscard]] static std::optional<model_type> decode_indexed_value(const indexed_json_cursor& cursor, std::size_t depth, json_parse_budget& budget, std::optional<std::string_view> discriminator = {}) {
        if (depth > max_json_depth || cursor.kind() != json_node_kind::object) {
            return std::nullopt;
        }
        auto value = model::model_access::empty<model_type>();
        if (!materialize_indexed_json(value, cursor, depth, budget, discriminator)) {
            return std::nullopt;
        }
        return value;
    }

    template <typename model_type>
    static void apply_defaults(model_type& value) {
        visit_model_fields(value, [](const auto&, auto& slot) {
            slot.apply_default();
        });
    }

    template <typename slot_type>
    [[nodiscard]] static bool parse_json_field_slot(slot_type& slot, model::parse_slot_state& slot_state, std::string_view& value_input, std::size_t depth, json_parse_budget& budget) {
        if (slot.is_present()) {
            slot_state = model::parse_slot_state::duplicate;
            slot.mark_present_without_value();
            return budget.skip_value(value_input, depth + 1);
        }
        using unwrapped_slot_type = std::remove_cvref_t<slot_type>;
        using value_type = typename unwrapped_slot_type::value_type;
        skip_json_whitespace(value_input);
        if (value_input.starts_with("null")) {
            if (!budget.consume_scanned_token()) {
                return false;
            }
            value_input.remove_prefix(4);
            if constexpr (unwrapped_slot_type::nullable) {
                slot.mark_null();
                slot_state = model::parse_slot_state::valid;
            } else {
                slot_state = model::parse_slot_state::invalid_type;
                slot.mark_present_without_value();
            }
            return true;
        }
        const auto element_checkpoint = budget.element_checkpoint();
        bool element_had_issue = false;
        if (auto parsed_value = parse_json_value<value_type, unwrapped_slot_type::binary_encoding, unwrapped_slot_type::stringify_int64>(value_input, depth + 1, budget, &element_had_issue); parsed_value) {
            if (element_had_issue) {
                slot_state = model::parse_slot_state::element_invalid;
                slot.mark_present_without_value();
            } else {
                slot_state = model::parse_slot_state::valid;
                slot.emplace_parsed(std::move(*parsed_value));
            }
            return true;
        }
        if (budget.exhausted()) {
            return false;
        }
        if (element_had_issue) {
            // Child/element parser already consumed the container and recorded the exact inner issue.
            slot_state = model::parse_slot_state::element_invalid;
            slot.mark_present_without_value();
            return true;
        }
        budget.restore_elements(element_checkpoint);
        if (!budget.skip_value(value_input, depth + 1)) {
            return false;
        }
        slot_state = model::parse_slot_state::invalid_type;
        slot.mark_present_without_value();
        return true;
    }

    template <typename model_type>
    [[nodiscard]] static bool visit_json_field(model_type& value, json_parse_states<model_type>& states, std::string_view key, std::string_view& value_input, std::size_t depth, json_parse_budget& budget, std::optional<std::string_view> discriminator, bool charge_key_token = true) {
        if (charge_key_token && !budget.consume_scanned_token()) {
            return false;
        }
        const bool is_discriminator = discriminator == key;
        bool field_result = true;
        const bool matched = model::visit_model_field_by_wire_name(value, model::model_access::schema<model_type>(), key, field_result, [&](auto& slot) -> bool {
            using unwrapped_slot_type = std::remove_cvref_t<decltype(slot)>;
            if (is_discriminator && slot.wire_name() != key) {
                return budget.skip_value(value_input, depth + 1);
            }
            auto& slot_state = states[unwrapped_slot_type::index];
            using field_value_type = typename unwrapped_slot_type::value_type;
            if constexpr (is_model<field_value_type> || is_tagged_variant<field_value_type> || is_ruvia_array<field_value_type> || is_ruvia_boxed_array<field_value_type> || is_ruvia_map<field_value_type>) {
                const model::model_path field_path(budget.path(), slot.wire_name());
                const json_parse_budget::path_scope scope(budget, field_path);
                return parse_json_field_slot(slot, slot_state, value_input, depth, budget);
            } else {
                return parse_json_field_slot(slot, slot_state, value_input, depth, budget);
            }
        });
        if (matched) {
            return field_result;
        }
        if (is_discriminator) {
            return budget.skip_value(value_input, depth + 1);
        }
        if (budget.rejects_unknown_fields() && !budget.is_exempt_unknown_field(depth, key)) {
            const model::model_path unknown_path(budget.path(), key);
            const json_parse_budget::path_scope scope(budget, unknown_path);
            budget.record_unknown_field();
        }
        return budget.skip_value(value_input, depth + 1);
    }

    template <typename slot_type>
    [[nodiscard]] static bool decode_indexed_field_slot(slot_type& slot, model::parse_slot_state& slot_state, const indexed_json_cursor& value_cursor, std::size_t depth, json_parse_budget& budget) {
        if (slot.is_present()) {
            slot_state = model::parse_slot_state::duplicate;
            slot.mark_present_without_value();
            return skip_indexed_json_subtree_with_budget(value_cursor, budget);
        }
        using unwrapped_slot_type = std::remove_cvref_t<slot_type>;
        using value_type = typename unwrapped_slot_type::value_type;
        if (value_cursor.kind() == json_node_kind::null) {
            if (!budget.consume_scanned_token()) {
                return false;
            }
            if constexpr (unwrapped_slot_type::nullable) {
                slot.mark_null();
                slot_state = model::parse_slot_state::valid;
            } else {
                slot_state = model::parse_slot_state::invalid_type;
                slot.mark_present_without_value();
            }
            return true;
        }
        const auto element_checkpoint = budget.element_checkpoint();
        bool element_had_issue = false;
        if (auto parsed_value = decode_indexed_json_value<value_type, unwrapped_slot_type::binary_encoding, unwrapped_slot_type::stringify_int64>(value_cursor, depth + 1, budget, &element_had_issue); parsed_value) {
            if (element_had_issue) {
                slot_state = model::parse_slot_state::element_invalid;
                slot.mark_present_without_value();
            } else {
                slot_state = model::parse_slot_state::valid;
                slot.emplace_parsed(std::move(*parsed_value));
            }
            return true;
        }
        if (budget.exhausted()) {
            return false;
        }
        if (element_had_issue) {
            slot_state = model::parse_slot_state::element_invalid;
            slot.mark_present_without_value();
            return true;
        }
        budget.restore_elements(element_checkpoint);
        if (!skip_indexed_json_subtree_with_budget(value_cursor, budget)) {
            return false;
        }
        slot_state = model::parse_slot_state::invalid_type;
        slot.mark_present_without_value();
        return true;
    }

    template <typename model_type>
    [[nodiscard]] static bool visit_indexed_json_field(model_type& value, json_parse_states<model_type>& states, std::string_view key, const indexed_json_cursor& value_cursor, std::size_t depth, json_parse_budget& budget, std::optional<std::string_view> discriminator, bool charge_key_token = true) {
        if (charge_key_token && !budget.consume_scanned_token()) {
            return false;
        }
        const bool is_discriminator = discriminator == key;
        bool field_result = true;
        const bool matched = model::visit_model_field_by_wire_name(value, model::model_access::schema<model_type>(), key, field_result, [&](auto& slot) -> bool {
            using unwrapped_slot_type = std::remove_cvref_t<decltype(slot)>;
            if (is_discriminator && slot.wire_name() != key) {
                return skip_indexed_json_subtree_with_budget(value_cursor, budget);
            }
            auto& slot_state = states[unwrapped_slot_type::index];
            using field_value_type = typename unwrapped_slot_type::value_type;
            if constexpr (is_model<field_value_type> || is_tagged_variant<field_value_type> || is_ruvia_array<field_value_type> || is_ruvia_boxed_array<field_value_type> || is_ruvia_map<field_value_type>) {
                const model::model_path field_path(budget.path(), slot.wire_name());
                const json_parse_budget::path_scope scope(budget, field_path);
                return decode_indexed_field_slot(slot, slot_state, value_cursor, depth, budget);
            } else {
                return decode_indexed_field_slot(slot, slot_state, value_cursor, depth, budget);
            }
        });
        if (matched) {
            return field_result;
        }
        if (is_discriminator) {
            return skip_indexed_json_subtree_with_budget(value_cursor, budget);
        }
        if (budget.rejects_unknown_fields() && !budget.is_exempt_unknown_field(depth, key)) {
            const model::model_path unknown_path(budget.path(), key);
            const json_parse_budget::path_scope scope(budget, unknown_path);
            budget.record_unknown_field();
        }
        return skip_indexed_json_subtree_with_budget(value_cursor, budget);
    }

    template <typename model_type>
    [[nodiscard]] static bool finalize_json_model(model_type& value, const json_parse_states<model_type>& states, json_parse_budget& budget) {
        bool any_slot_issue = false;
        for (const auto slot_state : states) {
            if (slot_state == model::parse_slot_state::duplicate || slot_state == model::parse_slot_state::invalid_type || slot_state == model::parse_slot_state::element_invalid) {
                any_slot_issue = true;
                break;
            }
        }
        if (any_slot_issue) {
            if (!budget.has_issue_sink()) {
                return false;
            }
            visit_model_fields(value, [&](const auto&, const auto& slot) {
                using slot_type = std::remove_cvref_t<decltype(slot)>;
                const auto slot_state = states[slot_type::index];
                if (slot_state == model::parse_slot_state::duplicate) {
                    const model::model_path path(budget.path(), slot.wire_name());
                    budget.add_issue(path, "duplicate", "is duplicated");
                } else if (slot_state == model::parse_slot_state::invalid_type) {
                    const model::model_path path(budget.path(), slot.wire_name());
                    budget.add_issue(path, "invalid_type", model::expected_type_name<typename slot_type::value_type, slot_type::binary_encoding>());
                }
            });
            return true;
        }
        if constexpr (model::model_access::has_default<model_type>()) {
            if (!budget.unknown_rejected() && !budget.has_recorded_issues() && model_validation_access::structure_valid(value)) {
                apply_defaults(value);
            }
        }
        return true;
    }

private:
    template <typename model_type>
    static bool materialize_json(model_type& value, std::string_view& input, std::size_t depth, json_parse_budget& budget, std::optional<std::string_view> discriminator) {
        json_parse_states<model_type> states{};
        const auto visit_field = [&value, &states, depth, &budget, discriminator](std::string_view key, std::string_view& value_input) -> bool {
            return visit_json_field(value, states, key, value_input, depth, budget, discriminator);
        };
        const auto consume_key_allocation = [&budget](std::size_t bytes_value, bool first_chunk) noexcept {
            return budget.consume_owned_text_chunk(bytes_value, 1, first_chunk);
        };
        if (!consume_json_object_fields(input, depth, visit_field, consume_key_allocation)) {
            return false;
        }
        return finalize_json_model(value, states, budget);
    }

    template <typename model_type>
    static bool materialize_indexed_json(model_type& value, const indexed_json_cursor& cursor, std::size_t depth, json_parse_budget& budget, std::optional<std::string_view> discriminator) {
        json_parse_states<model_type> states{};
        if (cursor.doc_ != nullptr) {
            const auto& doc = *cursor.doc_;
            const auto& node = cursor.node();
            for (std::uint32_t i = 0; i < node.child_count_; ++i) {
                const auto& member = doc.members_[node.child_begin_ + i];
                if (!visit_indexed_json_field(value, states, doc.member_key(member), cursor.child(member.value_node_), depth, budget, discriminator)) {
                    return false;
                }
            }
        }
        return finalize_json_model(value, states, budget);
    }
};

template <typename field_type>
    requires is_schema_json_leaf<field_type>
struct json_schema_field_codec<field_type> final {
    [[nodiscard]] static std::optional<field_type> parse(std::string_view& remaining, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
        if constexpr (is_ruvia_enum<field_type>) {
            return parse_json_string_as(remaining, budget, 2, [](std::string_view text) noexcept {
                return try_parse_enum<field_type>(text);
            });
        } else if constexpr (is_tagged_variant<field_type>) {
            return parse_json_tagged_variant<field_type>(remaining, depth, budget, element_had_issue);
        } else {
            return model_parse_access::parse_value<field_type>(remaining, depth, budget);
        }
    }

    [[nodiscard]] static std::optional<field_type> decode_indexed(const indexed_json_cursor& cursor, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
        if constexpr (is_ruvia_enum<field_type>) {
            return decode_indexed_json_string_as(cursor, budget, 2, [](std::string_view text) noexcept {
                return try_parse_enum<field_type>(text);
            });
        } else if constexpr (is_tagged_variant<field_type>) {
            return decode_indexed_json_tagged_variant<field_type>(cursor, depth, budget, element_had_issue);
        } else {
            return model_parse_access::decode_indexed_value<field_type>(cursor, depth, budget);
        }
    }
};

template <typename value_type>
    requires contains_schema_json_type<value_type>
struct json_schema_validation_codec<value_type> final {
    [[nodiscard]] static bool structure_valid(const value_type& value) {
        return model_validation_access::value_structure_valid(value);
    }

    [[nodiscard]] static bool rules_valid([[maybe_unused]] const value_type& value) {
        if constexpr (model_validation_access::contains_model<value_type>()) {
            return model_validation_access::value_rules_valid(value);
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
            output.append_indexed_token(value.view(), json_token_options_access::document(value).get(), json_token_options_access::node_index(value), is_ruvia_json_object<t_type> ? json_node_kind::object : json_node_kind::null);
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
            output.append_compiled_member_key(slot.json_member_key(comma), slot.wire_name());
            if (kind == model::serialized_field_kind::value) {
                append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(output, slot.direct_value());
            } else {
                output.append_null();
            }
        } else {
            output.append(slot.json_member_key(comma));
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

namespace detail {
template <typename variant_type>
struct variant_discriminator;
}  // namespace detail

// Internally tagged discriminated union of RUVIA_MODEL types (`{"type":"card", ...}`).
template <fixed_string discriminator_field, typename... case_types>
class tagged_variant final {
    static_assert(sizeof...(case_types) > 0, "tagged_variant requires at least one tagged_case");
    static_assert((detail::is_model<typename case_types::type> && ...), "tagged_case alternatives must be RUVIA_MODEL types");
    static_assert(detail::model::json_member_key_size<discriminator_field>() != 0, "tagged_variant discriminator must be well-formed UTF-8");

    [[nodiscard]] static consteval bool valid_cases() {
        const std::array<std::string_view, sizeof...(case_types)> tags{case_types::tag.view()...};
        for (const auto t : tags) {
            if (t.empty() || !is_valid_utf8(t)) {
                return false;
            }
        }
        return detail::fixed_names_distinct(tags);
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
    tagged_variant() noexcept(std::is_nothrow_default_constructible_v<std::variant<typename case_types::type...>>) = default;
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
        value_(make_variant_alternative(std::forward<alt_type>(alt))) {}

    [[nodiscard]] tagged_variant clone() const {
        return clone_index(*this);
    }

    [[nodiscard]] std::size_t index() const noexcept {
        return value_.index();
    }

    [[nodiscard]] std::string_view tag() const noexcept {
        static constexpr std::array<std::string_view, sizeof...(case_types)> tags{case_types::tag.view()...};
        return tags[value_.index()];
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
    template <typename v_type>
    friend std::optional<v_type> detail::parse_json_tagged_variant(std::string_view&, std::size_t, detail::json_parse_budget&, bool*);
    template <typename v_type>
    friend std::optional<v_type> detail::decode_indexed_json_tagged_variant(const detail::indexed_json_cursor&, std::size_t, detail::json_parse_budget&, bool*);

    using first_case_type = std::variant_alternative_t<0, std::variant<typename case_types::type...>>;

    [[nodiscard]] static tagged_variant make_empty() noexcept {
        return tagged_variant(empty_tag{}, std::in_place_index<0>, detail::model::model_access::empty<first_case_type>());
    }

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept {
        return visit([address](const auto& alt) {
            return detail::model_move_guard::owns(alt, address);
        });
    }

    static constexpr auto discriminator_key_ = detail::model::make_json_member_key<discriminator_field>();

    template <typename output_type>
    void append_json(output_type& output) const {
        const std::string_view disc_key(discriminator_key_.data() + 1, discriminator_key_.size() - 1);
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

    template <typename alt_type>
    [[nodiscard]] static std::variant<typename case_types::type...> make_variant_alternative(alt_type&& alt) {
        return std::variant<typename case_types::type...>(
            std::in_place_index<case_index_of<std::remove_cvref_t<alt_type>>()>,
            detail::clone_model_value(std::forward<alt_type>(alt)));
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

    using variant_type = std::variant<typename case_types::type...>;
    variant_type value_{};
};

}  // namespace ruvia

namespace ruvia::detail {

struct scanned_json_member final {
    std::string_view key_;
    std::string owned_key_;
    bool has_owned_key_{false};
    std::string_view raw_value_;

    [[nodiscard]] std::string_view key_view() const noexcept {
        return has_owned_key_ ? std::string_view(owned_key_) : key_;
    }
};

template <typename variant_type>
struct variant_discriminator;

template <fixed_string discriminator, typename... case_types>
struct variant_discriminator<tagged_variant<discriminator, case_types...>> final {
    using variant_type = tagged_variant<discriminator, case_types...>;
    static constexpr std::string_view name = discriminator.view();

    template <std::size_t idx, typename case_type, typename... rest_types>
    [[nodiscard]] static std::optional<variant_type> parse_direct_impl(std::string_view tag_text, std::string_view& probe, std::string_view disc_val_slice, std::size_t depth, json_parse_budget& budget, bool& matched_tag, bool& duplicate_disc) {
        if (tag_text == case_type::tag.view()) {
            matched_tag = true;
            using alt_type = typename case_type::type;
            auto alt = model::model_access::empty<alt_type>();
            model_parse_access::json_parse_states<alt_type> states{};
            const auto issue_ckpt = budget.issue_count();
            const bool prev_had_issues = budget.has_recorded_issues();
            const bool prev_unknown_rejected = budget.unknown_rejected();

            std::string_view disc_cursor = disc_val_slice;
            if (!model_parse_access::visit_json_field(alt, states, name, disc_cursor, depth, budget, name, false)) {
                return std::nullopt;
            }

            std::string decoded_key;
            bool key_started = false;
            bool saw_duplicate = false;
            while (true) {
                skip_json_whitespace(probe);
                if (probe.empty()) {
                    return std::nullopt;
                }
                if (probe.front() == '}') {
                    probe.remove_prefix(1);
                    break;
                }
                if (probe.front() != ',') {
                    return std::nullopt;
                }
                probe.remove_prefix(1);
                key_started = false;
                if (!budget.consume_scanned_token()) {
                    return std::nullopt;
                }
                const auto member_key_tok = parse_json_string(probe, &decoded_key, [&](std::size_t bytes_value) noexcept {
                    const bool first = !std::exchange(key_started, true);
                    return budget.consume_owned_text_chunk(bytes_value, 1, first);
                });
                if (!member_key_tok.has_value() || !consume_json_char(probe, ':')) {
                    return std::nullopt;
                }
                const std::string_view member_key = json_string_text(*member_key_tok, decoded_key);
                if (member_key == name) {
                    saw_duplicate = true;
                    if (!budget.skip_value(probe, depth + 1)) {
                        return std::nullopt;
                    }
                    continue;
                }
                if (!model_parse_access::visit_json_field(alt, states, member_key, probe, depth, budget, name, false)) {
                    return std::nullopt;
                }
            }

            if (saw_duplicate) {
                // Only diagnose duplication after consuming the closing brace.
                duplicate_disc = true;
                budget.restore_issues(issue_ckpt, prev_had_issues, prev_unknown_rejected);
                return std::nullopt;
            }
            if (!model_parse_access::finalize_json_model(alt, states, budget)) {
                return std::nullopt;
            }
            return variant_type(typename variant_type::empty_tag{}, std::in_place_index<idx>, std::move(alt));
        }
        if constexpr (sizeof...(rest_types) > 0) {
            return parse_direct_impl<idx + 1, rest_types...>(tag_text, probe, disc_val_slice, depth, budget, matched_tag, duplicate_disc);
        } else {
            return std::nullopt;
        }
    }

    template <std::size_t idx, typename case_type, typename... rest_types>
    [[nodiscard]] static std::optional<variant_type> parse_scanned_impl(std::string_view tag_text, const std::vector<scanned_json_member>& members, std::size_t depth, json_parse_budget& budget, bool& matched_tag) {
        if (tag_text == case_type::tag.view()) {
            matched_tag = true;
            using alt_type = typename case_type::type;
            auto alt = model::model_access::empty<alt_type>();
            model_parse_access::json_parse_states<alt_type> states{};
            for (const auto& member : members) {
                std::string_view value_cursor = member.raw_value_;
                if (!model_parse_access::visit_json_field(alt, states, member.key_view(), value_cursor, depth, budget, name, false)) {
                    return std::nullopt;
                }
            }
            if (!model_parse_access::finalize_json_model(alt, states, budget)) {
                return std::nullopt;
            }
            return variant_type(typename variant_type::empty_tag{}, std::in_place_index<idx>, std::move(alt));
        }
        if constexpr (sizeof...(rest_types) > 0) {
            return parse_scanned_impl<idx + 1, rest_types...>(tag_text, members, depth, budget, matched_tag);
        } else {
            return std::nullopt;
        }
    }

    [[nodiscard]] static std::optional<variant_type> parse_direct(std::string_view tag_text, std::string_view& probe, std::string_view disc_val_slice, std::size_t depth, json_parse_budget& budget, bool& matched_tag, bool& duplicate_disc) {
        return parse_direct_impl<0, case_types...>(tag_text, probe, disc_val_slice, depth, budget, matched_tag, duplicate_disc);
    }

    [[nodiscard]] static std::optional<variant_type> parse_scanned(std::string_view tag_text, const std::vector<scanned_json_member>& members, std::size_t depth, json_parse_budget& budget, bool& matched_tag) {
        return parse_scanned_impl<0, case_types...>(tag_text, members, depth, budget, matched_tag);
    }

    template <std::size_t idx, typename case_type, typename... rest_types>
    [[nodiscard]] static std::optional<variant_type> decode_indexed_impl(std::string_view tag_text, const indexed_json_cursor& cursor, std::size_t depth, json_parse_budget& budget, bool& matched_tag) {
        if (tag_text == case_type::tag.view()) {
            matched_tag = true;
            using alt_type = typename case_type::type;
            auto alt = model::model_access::empty<alt_type>();
            model_parse_access::json_parse_states<alt_type> states{};
            const auto& doc = *cursor.doc_;
            const auto& node = cursor.node();
            for (std::uint32_t i = 0; i < node.child_count_; ++i) {
                const auto& member = doc.members_[node.child_begin_ + i];
                if (!model_parse_access::visit_indexed_json_field(alt, states, doc.member_key(member), cursor.child(member.value_node_), depth, budget, name, false)) {
                    return std::nullopt;
                }
            }
            if (!model_parse_access::finalize_json_model(alt, states, budget)) {
                return std::nullopt;
            }
            return variant_type(typename variant_type::empty_tag{}, std::in_place_index<idx>, std::move(alt));
        }
        if constexpr (sizeof...(rest_types) > 0) {
            return decode_indexed_impl<idx + 1, rest_types...>(tag_text, cursor, depth, budget, matched_tag);
        } else {
            return std::nullopt;
        }
    }

    [[nodiscard]] static std::optional<variant_type> decode_indexed(std::string_view tag_text, const indexed_json_cursor& cursor, std::size_t depth, json_parse_budget& budget, bool& matched_tag) {
        return decode_indexed_impl<0, case_types...>(tag_text, cursor, depth, budget, matched_tag);
    }
};

template <typename variant_type>
[[nodiscard]] std::optional<variant_type> decode_indexed_json_tagged_variant(const indexed_json_cursor& cursor, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
    if (depth > max_json_depth || budget.exhausted() || cursor.kind() != json_node_kind::object) {
        return std::nullopt;
    }

    constexpr auto disc_name = variant_discriminator<variant_type>::name;
    const model::model_path disc_path(budget.path(), disc_name);

    const auto reject_discriminator = [&](std::string_view code, std::string_view message) -> std::optional<variant_type> {
        if (budget.has_issue_sink()) {
            budget.add_issue(disc_path, code, message);
            if (element_had_issue != nullptr) {
                *element_had_issue = true;
            }
        }
        return std::nullopt;
    };

    if (!cursor.doc_ || cursor.node().child_count_ == 0) {
        return reject_discriminator("required", "is required");
    }

    const auto& doc = *cursor.doc_;
    const auto& node = cursor.node();
    if (!budget.consume_scanned_tokens(node.child_count_)) {
        return std::nullopt;
    }

    const auto skip_all_member_values = [&]() noexcept -> bool {
        for (std::uint32_t i = 0; i < node.child_count_; ++i) {
            if (!skip_indexed_json_subtree_with_budget(cursor.child(doc.members_[node.child_begin_ + i].value_node_), budget)) {
                return false;
            }
        }
        return true;
    };

    const auto match = find_json_document_member(doc, cursor.node_index_, disc_name);
    if (match.status_ == unique_lookup_status::absent) {
        if (!skip_all_member_values()) {
            return std::nullopt;
        }
        return reject_discriminator("required", "is required");
    }
    if (match.status_ == unique_lookup_status::repeated) {
        if (!skip_all_member_values()) {
            return std::nullopt;
        }
        return reject_discriminator("duplicate", "is duplicated");
    }

    const auto& disc_node = doc.nodes_[match.value_];
    if (disc_node.kind_ != json_node_kind::string) {
        if (!skip_all_member_values()) {
            return std::nullopt;
        }
        return reject_discriminator("invalid_type", "must be a string");
    }

    std::string decoded_tag;
    std::string_view tag_text;
    if (!disc_node.escaped_) {
        tag_text = std::string_view(doc.base_ptr_ + disc_node.offset_ + 1, disc_node.length_ - 2);
    } else {
        auto tag_slice = doc.node_slice(disc_node);
        bool tag_started = false;
        const auto tag_tok = parse_json_string(tag_slice, &decoded_tag, [&](std::size_t bytes_value) noexcept {
            const bool first_chunk = !std::exchange(tag_started, true);
            return budget.consume_owned_text_chunk(bytes_value, 1, first_chunk);
        });
        if (!tag_tok.has_value()) {
            return std::nullopt;
        }
        tag_text = json_string_text(*tag_tok, decoded_tag);
    }

    bool matched_tag = false;
    auto parsed = variant_discriminator<variant_type>::decode_indexed(tag_text, cursor, depth, budget, matched_tag);
    if (!matched_tag) {
        if (!skip_all_member_values()) {
            return std::nullopt;
        }
        return reject_discriminator("one_of", "unknown discriminator tag");
    }
    return parsed;
}

template <typename variant_type>
[[nodiscard]] std::optional<variant_type> parse_json_tagged_variant(std::string_view& input, std::size_t depth, json_parse_budget& budget, bool* element_had_issue) {
    if (depth > max_json_depth || budget.exhausted()) {
        return std::nullopt;
    }
    auto probe = input;
    if (!consume_json_char(probe, '{')) {
        return std::nullopt;
    }

    constexpr auto disc_name = variant_discriminator<variant_type>::name;
    const model::model_path disc_path(budget.path(), disc_name);

    const auto reject_discriminator = [&](std::string_view code, std::string_view message) -> std::optional<variant_type> {
        if (budget.has_issue_sink()) {
            budget.add_issue(disc_path, code, message);
            if (element_had_issue != nullptr) {
                *element_had_issue = true;
            }
            input = probe;
        }
        return std::nullopt;
    };

    skip_json_whitespace(probe);
    if (probe.empty()) {
        return std::nullopt;
    }
    if (probe.front() == '}') {
        probe.remove_prefix(1);
        return reject_discriminator("required", "is required");
    }

    std::string decoded_key;
    bool key_started = false;
    const auto consume_key_chunk = [&budget, &key_started](std::size_t bytes_value) noexcept {
        const bool first = !std::exchange(key_started, true);
        return budget.consume_owned_text_chunk(bytes_value, 1, first);
    };
    const auto consume_remaining_for_duplicate_check = [&](bool& duplicate_disc) -> bool {
        std::string extra_decoded_key;
        bool extra_started = false;
        while (true) {
            skip_json_whitespace(probe);
            if (probe.empty()) {
                return false;
            }
            if (probe.front() == '}') {
                probe.remove_prefix(1);
                return true;
            }
            if (probe.front() != ',') {
                return false;
            }
            probe.remove_prefix(1);
            extra_started = false;
            if (!budget.consume_scanned_token()) {
                return false;
            }
            const auto ktok = parse_json_string(probe, &extra_decoded_key, [&](std::size_t bytes_value) noexcept {
                const bool first = !std::exchange(extra_started, true);
                return budget.consume_owned_text_chunk(bytes_value, 1, first);
            });
            if (!ktok.has_value() || !consume_json_char(probe, ':')) {
                return false;
            }
            if (json_string_text(*ktok, extra_decoded_key) == disc_name) {
                duplicate_disc = true;
            }
            if (!budget.skip_value(probe, depth + 1)) {
                return false;
            }
        }
    };

    if (!budget.consume_scanned_token()) {
        return std::nullopt;
    }
    const auto first_key_tok = parse_json_string(probe, &decoded_key, consume_key_chunk);
    if (!first_key_tok.has_value() || !consume_json_char(probe, ':')) {
        return std::nullopt;
    }
    const std::string_view first_key = json_string_text(*first_key_tok, decoded_key);

    if (first_key == disc_name) {
        skip_json_whitespace(probe);
        const auto disc_val_start = probe;
        std::string decoded_tag;
        bool tag_started = false;
        const auto tag_tok = parse_json_string(probe, &decoded_tag, [&](std::size_t bytes_value) noexcept {
            const bool first = !std::exchange(tag_started, true);
            return budget.consume_owned_text_chunk(bytes_value, 1, first);
        });
        if (!tag_tok.has_value()) {
            if (budget.exhausted() || !budget.skip_value(probe, depth + 1)) {
                return std::nullopt;
            }
            bool duplicate_disc = false;
            if (!consume_remaining_for_duplicate_check(duplicate_disc)) {
                return std::nullopt;
            }
            if (duplicate_disc) {
                return reject_discriminator("duplicate", "is duplicated");
            }
            return reject_discriminator("invalid_type", "must be a string");
        }
        const auto disc_val_slice = disc_val_start.substr(0, disc_val_start.size() - probe.size());
        const auto tag_text = json_string_text(*tag_tok, decoded_tag);
        bool matched_tag = false;
        bool duplicate_disc = false;
        auto parsed = variant_discriminator<variant_type>::parse_direct(tag_text, probe, disc_val_slice, depth, budget, matched_tag, duplicate_disc);
        if (!matched_tag) {
            if (!consume_remaining_for_duplicate_check(duplicate_disc)) {
                return std::nullopt;
            }
            if (duplicate_disc) {
                return reject_discriminator("duplicate", "is duplicated");
            }
            return reject_discriminator("one_of", "unknown discriminator tag");
        }
        if (duplicate_disc) {
            return reject_discriminator("duplicate", "is duplicated");
        }
        if (!parsed.has_value()) {
            return std::nullopt;
        }
        input = probe;
        return parsed;
    }

    const auto elem_checkpoint = budget.element_checkpoint();
    std::vector<scanned_json_member> members;
    std::size_t disc_count = 0;
    std::string_view disc_raw_value{};
    const auto push_member = [&](const json_string_token& ktok, std::string& dk) -> bool {
        skip_json_whitespace(probe);
        const auto v_start = probe;
        if (!budget.skip_value(probe, depth + 1)) {
            return false;
        }
        const auto raw_val = v_start.substr(0, v_start.size() - probe.size());
        const std::string_view kview = json_string_text(ktok, dk);
        if (kview == disc_name) {
            ++disc_count;
            disc_raw_value = raw_val;
        }
        if (!reserve_json_entries(members, 1, budget)) {
            return false;
        }
        if (ktok.encoding() == json_string_encoding::escaped) {
            members.push_back(scanned_json_member{{}, std::move(dk), true, raw_val});
            dk.clear();
        } else {
            members.push_back(scanned_json_member{ktok.raw(), {}, false, raw_val});
        }
        return true;
    };

    if (!push_member(*first_key_tok, decoded_key)) {
        return std::nullopt;
    }
    while (true) {
        skip_json_whitespace(probe);
        if (probe.empty()) {
            return std::nullopt;
        }
        if (probe.front() == '}') {
            probe.remove_prefix(1);
            break;
        }
        if (probe.front() != ',') {
            return std::nullopt;
        }
        probe.remove_prefix(1);
        key_started = false;
        if (!budget.consume_scanned_token()) {
            return std::nullopt;
        }
        const auto ktok = parse_json_string(probe, &decoded_key, consume_key_chunk);
        if (!ktok.has_value() || !consume_json_char(probe, ':')) {
            return std::nullopt;
        }
        if (!push_member(*ktok, decoded_key)) {
            return std::nullopt;
        }
    }

    if (disc_count == 0) {
        return reject_discriminator("required", "is required");
    }
    if (disc_count > 1) {
        return reject_discriminator("duplicate", "is duplicated");
    }
    std::string decoded_tag;
    bool tag_started = false;
    auto tag_cursor = disc_raw_value;
    const auto tag_token = parse_json_string(tag_cursor, &decoded_tag, [&](std::size_t bytes_value) noexcept {
        const bool first_chunk = !std::exchange(tag_started, true);
        return budget.consume_owned_text_chunk(bytes_value, 1, first_chunk);
    });
    if (!tag_token.has_value()) {
        if (budget.exhausted()) {
            return std::nullopt;
        }
        return reject_discriminator("invalid_type", "must be a string");
    }
    const auto tag_text = json_string_text(*tag_token, decoded_tag);
    budget.restore_elements(elem_checkpoint);
    bool matched_tag = false;
    auto parsed = variant_discriminator<variant_type>::parse_scanned(tag_text, members, depth, budget, matched_tag);
    if (!matched_tag) {
        return reject_discriminator("one_of", "unknown discriminator tag");
    }
    if (!parsed.has_value()) {
        return std::nullopt;
    }
    input = probe;
    return parsed;
}

enum class json_input_kind : std::uint8_t { value,
    jwt_claims };

// The caller validated the initial quotas. A nested token's remaining
// allowance can legitimately be zero and must not be reset or revalidated.
template <model_field_type t_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_json_with_budget(std::string_view body, model_parse_options options, json_input_kind kind = json_input_kind::value) {
    std::vector<validation_issue> issues;
    bool had_recorded_issues = false;
    json_parse_budget budget(json_parse_budget::remaining_budget_tag{}, options, &issues);
    budget.set_exempt_top_level_jwt_claims(kind == json_input_kind::jwt_claims);
    auto parsed_value = parse_complete_json_value<t_type>(body, budget, had_recorded_issues);
    if (!parsed_value) {
        if (had_recorded_issues) {
            return tl::unexpected(make_model_validation_error(false, std::move(issues)));
        }
        const bool object = is_ruvia_json_object<t_type> || kind == json_input_kind::jwt_claims;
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

namespace detail {

template <typename model_type>
[[nodiscard]] tl::expected<model_type, model_parse_error> decode_indexed_json_with_budget(const indexed_json_cursor& cursor, model_parse_options options) {
    std::vector<validation_issue> issues;
    bool had_recorded_issues = false;
    json_parse_budget budget(json_parse_budget::remaining_budget_tag{}, options, &issues);
    auto parsed_value = decode_complete_indexed_json_value<model_type>(cursor, budget, had_recorded_issues);
    if (!parsed_value) {
        if (had_recorded_issues) {
            return tl::unexpected(make_model_validation_error(false, std::move(issues)));
        }
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, "invalid JSON value"));
    }
    return finish_model_parse(std::move(*parsed_value), std::move(issues), had_recorded_issues);
}

}  // namespace detail

template <typename model_type, typename token_type>
    requires((ruvia_model<model_type> || ruvia_tagged_variant<model_type>) && (std::same_as<token_type, json_value> || std::same_as<token_type, json_object>))
[[nodiscard]] tl::expected<model_type, model_parse_error> from_json(const token_type& value) {
    return detail::decode_indexed_json_with_budget<model_type>(detail::json_token_options_access::cursor(value), detail::json_token_options_access::effective_options(value));
}

template <typename model_type, typename token_type>
    requires((ruvia_model<model_type> || ruvia_tagged_variant<model_type>) && (std::same_as<token_type, json_value> || std::same_as<token_type, json_object>))
[[nodiscard]] tl::expected<model_type, model_parse_error> from_json(const token_type& value, model_parse_options options) {
    detail::validate_model_parse_options(options);
    return detail::decode_indexed_json_with_budget<model_type>(detail::json_token_options_access::cursor(value), detail::json_token_options_access::tighten(options, detail::json_token_options_access::effective_options(value)));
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
