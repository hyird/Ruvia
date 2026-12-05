#pragma once

#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/fixed_string.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_schema.h"
#include "ruvia/model_value.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

struct model_parse_access final {
    template <typename model_type>
    [[nodiscard]] static std::optional<model_type> parse_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, std::optional<std::string_view> discriminator = {}) {
        if (depth > max_json_depth) {
            return std::nullopt;
        }
        auto value = model::model_access::empty<model_type>();
        if (!materialize_json(value, input, depth, string_storage, budget, discriminator)) {
            return std::nullopt;
        }
        return value;
    }

private:
    template <typename model_type>
    static void apply_defaults(model_type& value) {
        model::visit_model_fields(value, model::model_access::schema<model_type>(), [](const auto&, auto& slot) {
            slot.apply_default();
        });
    }

    template <typename slot_type>
    [[nodiscard]] static bool parse_json_field_slot(slot_type& slot, std::string_view& value_input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget) {
        if (slot.is_present()) {
            slot.mark_duplicate();
            return budget.skip_value(value_input, depth + 1);
        }
        using unwrapped_slot_type = std::remove_cvref_t<slot_type>;
        using value_type = typename unwrapped_slot_type::value_type;
        skip_json_whitespace(value_input);
        if (value_input.starts_with("null")) {
            value_input.remove_prefix(4);
            if constexpr (unwrapped_slot_type::nullable) {
                slot.mark_null();
            } else {
                slot.mark_invalid_type();
            }
            return true;
        }
        const auto element_checkpoint = budget.element_checkpoint();
        bool element_had_issue = false;
        if (auto parsed_value = parse_json_value<value_type, unwrapped_slot_type::binary_encoding, unwrapped_slot_type::stringify_int64>(value_input, depth + 1, string_storage, budget, &element_had_issue); parsed_value) {
            if (element_had_issue) {
                slot.mark_element_invalid();
            } else {
                model_value_factory::emplace_parsed(slot, std::move(*parsed_value));
            }
            return true;
        }
        if (budget.exhausted()) {
            return false;
        }
        if (element_had_issue) {
            // Child/element parser already consumed the container and recorded the exact inner issue.
            slot.mark_element_invalid();
            return true;
        }
        budget.restore_elements(element_checkpoint);
        if (!budget.skip_value(value_input, depth + 1)) {
            return false;
        }
        slot.mark_invalid_type();
        return true;
    }

    template <typename model_type>
    [[nodiscard]] static bool visit_json_field(model_type& value, std::string_view key, std::string_view& value_input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, std::optional<std::string_view> discriminator) {
        const bool is_discriminator = discriminator == key;
        bool field_result = true;
        const bool matched = model::visit_model_field_by_wire_name(value, model::model_access::schema<model_type>(), key, field_result, [&](auto& slot) -> bool {
            if (is_discriminator && slot.wire_name() != key) {
                return budget.skip_value(value_input, depth + 1);
            }
            using field_value_type = typename std::remove_cvref_t<decltype(slot)>::value_type;
            if constexpr (is_model<field_value_type> || is_tagged_variant<field_value_type> || is_ruvia_array<field_value_type> || is_ruvia_boxed_array<field_value_type> || is_ruvia_map<field_value_type>) {
                const model::model_path field_path(budget.path(), slot.wire_name());
                const json_parse_budget::path_scope scope(budget, field_path);
                return parse_json_field_slot(slot, value_input, depth, string_storage, budget);
            } else {
                return parse_json_field_slot(slot, value_input, depth, string_storage, budget);
            }
        });
        if (matched) {
            return field_result;
        }
        if (is_discriminator) {
            return budget.skip_value(value_input, depth + 1);
        }
        if (budget.rejects_unknown_fields()) {
            const model::model_path unknown_path(budget.path(), key);
            const json_parse_budget::path_scope scope(budget, unknown_path);
            budget.record_unknown_field();
        }
        return budget.skip_value(value_input, depth + 1);
    }

    template <typename model_type>
    static bool materialize_json(model_type& value, std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, std::optional<std::string_view> discriminator) {
        const auto visit_field = [&value, depth, string_storage, &budget, discriminator](std::string_view key, std::string_view& value_input) -> bool {
            return visit_json_field(value, key, value_input, depth, string_storage, budget, discriminator);
        };
        const auto consume_key_allocation = [&budget](std::size_t bytes_value, bool first_chunk) noexcept {
            return budget.consume_owned_text_chunk(bytes_value, 1, first_chunk);
        };
        const bool valid = consume_json_object_fields(input, depth, visit_field, consume_key_allocation);
        if constexpr (model::model_access::has_default<model_type>()) {
            if (valid && !budget.unknown_rejected() && !budget.has_recorded_issues() && model_validation_access::structure_valid(value)) {
                apply_defaults(value);
            }
        }
        return valid;
    }
};

template <typename variant_type>
[[nodiscard]] std::optional<variant_type> parse_json_tagged_variant(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue);

template <typename field_type>
    requires is_schema_json_leaf<field_type>
struct json_schema_field_codec<field_type> final {
    [[nodiscard]] static std::optional<field_type> parse(std::string_view& remaining, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue) {
        if constexpr (is_ruvia_enum<field_type>) {
            std::string decoded;
            bool started = false;
            const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
                const bool first = !std::exchange(started, true);
                return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
            });
            if (!token) {
                return std::nullopt;
            }
            return try_parse_enum<field_type>(json_string_text(*token, decoded));
        } else if constexpr (is_tagged_variant<field_type>) {
            return parse_json_tagged_variant<field_type>(remaining, depth, string_storage, budget, element_had_issue);
        } else {
            return model_parse_access::parse_value<field_type>(remaining, depth, string_storage, budget);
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
    template <typename model_type>
    [[nodiscard]] static std::size_t size_hint(const model_type& model);

    template <typename model_type, typename output_type>
    static void append(output_type& output, const model_type& model);

    template <typename model_type, typename output_type>
    static void append_members_only(output_type& output, const model_type& model, std::optional<json_discriminator> discriminator = {});
};

template <typename value_type>
consteval std::size_t json_fixed_scalar_size_hint() noexcept {
    using t_type = std::remove_cvref_t<value_type>;
    if constexpr (std::is_same_v<t_type, bool>) {
        return 5;
    } else if constexpr (is_model_integer<t_type>) {
        return static_cast<std::size_t>(std::numeric_limits<t_type>::digits10) + 5;
    } else if constexpr (is_model_floating<t_type>) {
        return 32;
    } else if constexpr (is_ruvia_uuid<t_type>) {
        return 38;
    } else if constexpr (is_ruvia_decimal<t_type>) {
        return 34;
    } else if constexpr (is_chrono_timestamp<t_type>) {
        return 32;
    } else if constexpr (is_civil_date<t_type>) {
        return 12;
    } else {
        return 0;
    }
}

template <typename value_type, bytes_encoding bin_encoding = bytes_encoding::base64>
[[nodiscard]] std::size_t json_size_hint_value(const value_type& value) {
    using t_type = std::remove_cvref_t<value_type>;
    if constexpr (json_fixed_scalar_size_hint<t_type>() != 0) {
        return json_fixed_scalar_size_hint<t_type>();
    } else if constexpr (is_ruvia_enum<t_type>) {
        const auto formatted = try_format_enum(value);
        return formatted ? json_string_size_hint(*formatted) : 16;
    } else if constexpr (is_ruvia_bytes<t_type>) {
        if constexpr (bin_encoding == bytes_encoding::hex) {
            return value.size() * 2 + 2;
        } else {
            return base64_encoded_size(value.size(), bin_encoding == bytes_encoding::base64url ? base64_padding::forbidden : base64_padding::required) + 2;
        }
    } else if constexpr (is_ruvia_string<t_type>) {
        return json_string_size_hint(value.view());
    } else if constexpr (is_model<t_type>) {
        return model_json_access::size_hint(value);
    } else if constexpr (is_tagged_variant<t_type>) {
        return value.json_size_hint();
    } else if constexpr (is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type>) {
        return value.view().size();
    } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
        constexpr std::size_t item_hint = [] {
            if constexpr (is_ruvia_array<t_type>) {
                return json_fixed_scalar_size_hint<typename t_type::value_type>();
            } else {
                return std::size_t{0};
            }
        }();
        if constexpr (item_hint != 0) {
            return value.empty() ? 2 : 2 + value.size() * item_hint + (value.size() - 1);
        } else {
            std::size_t size = 2;
            bool first = true;
            for (const auto& item : value) {
                if (!first) {
                    ++size;
                }
                first = false;
                size += json_size_hint_value<typename t_type::value_type, bin_encoding>(item);
            }
            return size;
        }
    } else if constexpr (is_ruvia_map<t_type>) {
        std::size_t size = 2;
        bool first = true;
        for (const auto& entry : value) {
            if (!first) {
                ++size;
            }
            first = false;
            size += json_string_size_hint(entry.key_.view()) + 1 + json_size_hint_value(entry.value_);
        }
        return size;
    } else {
        static_assert(always_false<t_type>, "JSON output must use Ruvia model types");
    }
}

template <typename sequence_type, bytes_encoding bin_encoding = bytes_encoding::base64, typename output_type>
void append_json_sequence(output_type& output, const sequence_type& value) {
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

template <typename map_type, typename output_type>
void append_json_map(output_type& output, const map_type& value) {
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

template <typename value_type, bytes_encoding bin_encoding, bool stringify_i64, bool decimal_num, typename output_type>
void append_json_value(output_type& output, const value_type& value) {
    using t_type = std::remove_cvref_t<value_type>;
    if constexpr (std::is_same_v<t_type, bool>) {
        output.append(value ? std::string_view("true") : std::string_view("false"));
    } else if constexpr (is_model_integer<t_type>) {
        if constexpr (stringify_i64) {
            output.push_back('"');
            if constexpr (requires { output.append_integer(value); }) {
                output.append_integer(value);
            } else {
                append_decimal(output, value);
            }
            output.push_back('"');
        } else if constexpr (requires { output.append_integer(value); }) {
            output.append_integer(value);
        } else {
            append_decimal(output, value);
        }
    } else if constexpr (is_model_floating<t_type>) {
        if (!std::isfinite(value)) {
            output.append(std::string_view("null"));
            return;
        }
        if constexpr (requires { output.append_floating(value, ""); }) {
            output.append_floating(value, "JSON number cannot be formatted");
        } else {
            append_number(output, value, "JSON number cannot be formatted");
        }
    } else if constexpr (is_ruvia_bytes<t_type>) {
        if constexpr (std::same_as<output_type, std::string>) {
            append_model_binary(output, value.view(), bin_encoding);
        } else {
            output.append_via_string([&](std::string& scratch) {
                append_model_binary(scratch, value.view(), bin_encoding);
            });
        }
    } else if constexpr (is_ruvia_uuid<t_type>) {
        output.push_back('"');
        if constexpr (std::same_as<output_type, std::string>) {
            value.append_to(output);
        } else {
            output.append_via_string([&](std::string& scratch) {
                value.append_to(scratch);
            });
        }
        output.push_back('"');
    } else if constexpr (is_ruvia_decimal<t_type>) {
        if constexpr (!decimal_num) {
            output.push_back('"');
        }
        if constexpr (std::same_as<output_type, std::string>) {
            value.append_to(output);
        } else {
            output.append_via_string([&](std::string& scratch) {
                value.append_to(scratch);
            });
        }
        if constexpr (!decimal_num) {
            output.push_back('"');
        }
    } else if constexpr (is_chrono_timestamp<t_type>) {
        output.push_back('"');
        if constexpr (std::same_as<output_type, std::string>) {
            append_rfc3339(output, value);
        } else {
            output.append_via_string([&](std::string& scratch) {
                append_rfc3339(scratch, value);
            });
        }
        output.push_back('"');
    } else if constexpr (is_civil_date<t_type>) {
        output.push_back('"');
        if constexpr (std::same_as<output_type, std::string>) {
            append_civil_date(output, value);
        } else {
            output.append_via_string([&](std::string& scratch) {
                append_civil_date(scratch, value);
            });
        }
        output.push_back('"');
    } else if constexpr (is_ruvia_enum<t_type>) {
        append_json_string(output, require_enum_name(value));
    } else if constexpr (is_ruvia_string<t_type>) {
        append_json_string(output, value.view());
    } else if constexpr (is_model<t_type>) {
        model_json_access::append(output, value);
    } else if constexpr (is_tagged_variant<t_type>) {
        value.append_json(output);
    } else if constexpr (is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type>) {
        output.append(value.view());
    } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
        append_json_sequence<t_type, bin_encoding>(output, value);
    } else if constexpr (is_ruvia_map<t_type>) {
        append_json_map(output, value);
    } else {
        static_assert(always_false<t_type>, "JSON output must use Ruvia model types");
    }
}

namespace model {

enum class serialized_field_kind {
    value,
    null,
};

template <typename model_type, typename visitor_type>
void visit_serialized_fields(const model_type& value, visitor_type&& visitor, bool already_started = false) {
    bool first = !already_started;
    visit_model_fields(value, model_access::schema<model_type>(), [&](const auto&, const auto& slot) {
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

template <typename model_type>
std::size_t model_json_access::size_hint(const model_type& value) {
    std::size_t size = 2;
    model::visit_serialized_fields(value, [&size](const auto& slot, auto kind, bool comma) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        size += slot.json_member_key(comma).size();
        size += kind == model::serialized_field_kind::value ? json_size_hint_value<typename slot_type::value_type, slot_type::binary_encoding>(*slot.value()) : 4;
    });
    return size;
}

template <typename model_type, typename output_type>
void model_json_access::append_members_only(output_type& output, const model_type& value, std::optional<json_discriminator> discriminator) {
    model::visit_serialized_fields(value, [&](const auto& slot, auto kind, bool comma) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        if (discriminator && discriminator->name_ == slot.wire_name()) {
            if (kind == model::serialized_field_kind::value) {
                const auto& discriminator_value = *slot.value();
                if constexpr (is_ruvia_string<typename slot_type::value_type>) {
                    if (discriminator_value.view() == discriminator->tag_) {
                        return;
                    }
                } else {
                    std::string encoded;
                    append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(encoded, discriminator_value);
                    std::string_view token_input(encoded);
                    std::string decoded;
                    const auto token = parse_json_string(token_input, &decoded);
                    skip_json_whitespace(token_input);
                    if (token && token_input.empty() && json_string_text(*token, decoded) == discriminator->tag_) {
                        return;
                    }
                }
            }
            throw std::invalid_argument("model discriminator field does not match the tagged variant");
        }
        output.append(slot.json_member_key(comma));
        if (kind == model::serialized_field_kind::value) {
            append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(output, *slot.value());
        } else {
            output.append(std::string_view("null"));
        }
    }, discriminator.has_value());
}

template <typename model_type, typename output_type>
void model_json_access::append(output_type& output, const model_type& value) {
    output.push_back('{');
    append_members_only(output, value);
    output.push_back('}');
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
    tagged_variant() = default;
    tagged_variant(const tagged_variant&) = delete;
    tagged_variant& operator=(const tagged_variant&) = delete;
    tagged_variant(tagged_variant&&) noexcept = default;

    tagged_variant& operator=(tagged_variant&& other) {
        if (this == &other) {
            return *this;
        }
        if (other.owns_for_model(this)) {
            detail::throw_model_move_source_owns_destination();
        }
        auto rebound = std::move(other).rebind_for_model();
        value_ = std::move(rebound.value_);
        return *this;
    }

    template <typename alt_type>
        requires((std::is_same_v<std::remove_cvref_t<alt_type>, typename case_types::type> || ...))
    explicit tagged_variant(alt_type&& alt) :
        value_(std::in_place_index<case_index_of<std::remove_cvref_t<alt_type>>()>, detail::rebind_model_value(std::forward<alt_type>(alt))) {}

    [[nodiscard]] tagged_variant clone() const {
        return rebind_for_model();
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
        if constexpr (sizeof...(args_type) == 1 && ((std::same_as<std::remove_cvref_t<args_type>, alt_type> && !std::is_lvalue_reference_v<args_type&&> && !std::is_const_v<std::remove_reference_t<args_type>>) && ...)) {
            if ((detail::model_value_rebind_access::owns(args, this) || ...)) {
                detail::throw_model_move_source_owns_destination();
            }
        }
        alt_type staged = [&]() -> alt_type {
            if constexpr (sizeof...(args_type) == 1 && (std::same_as<std::remove_cvref_t<args_type>, alt_type> && ...)) {
                return detail::rebind_model_value(std::forward<args_type>(args)...);
            } else {
                alt_type constructed(std::forward<args_type>(args)...);
                detail::model_value_rebind_access::own_in_place(constructed);
                return constructed;
            }
        }();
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
    friend struct detail::model_value_rebind_access;
    friend struct detail::variant_discriminator<tagged_variant>;
    template <typename v_type, bytes_encoding, bool, bool, typename output_type>
    friend void detail::append_json_value(output_type&, const v_type&);
    template <typename v_type, bytes_encoding>
    friend std::size_t detail::json_size_hint_value(const v_type&);
    template <typename v_type>
    friend std::optional<v_type> detail::parse_json_tagged_variant(std::string_view&, std::size_t, detail::model_string_storage, detail::json_parse_budget&, bool*);

    static constexpr auto discriminator_key_ = detail::model::make_json_member_key<discriminator_field>();

    [[nodiscard]] std::size_t json_size_hint() const {
        return visit([this](const auto& alt) {
            return detail::model_json_access::size_hint(alt) + discriminator_key_.size() + json_string_size_hint(tag());
        });
    }

    template <typename output_type>
    void append_json(output_type& output) const {
        output.push_back('{');
        const std::string_view disc_key(discriminator_key_.data() + 1, discriminator_key_.size() - 1);
        output.append(disc_key);
        const auto active_tag = tag();
        append_json_string(output, active_tag);
        visit([&output, active_tag](const auto& alt) {
            detail::model_json_access::append_members_only(output, alt, detail::json_discriminator{discriminator_field.view(), active_tag});
        });
        output.push_back('}');
    }

    template <std::size_t idx = 0>
    [[nodiscard]] static tagged_variant rebind_index(const tagged_variant& src) {
        if (src.value_.index() == idx) {
            tagged_variant out(empty_tag{}, std::in_place_index<idx>, detail::rebind_model_value(std::get<idx>(src.value_)));
            return out;
        }
        if constexpr (idx + 1 < sizeof...(case_types)) {
            return rebind_index<idx + 1>(src);
        } else {
            std::terminate();
        }
    }

    struct empty_tag final {};
    template <std::size_t idx, typename arg_type>
    tagged_variant(empty_tag, std::in_place_index_t<idx>, arg_type&& arg) :
        value_(std::in_place_index<idx>, std::forward<arg_type>(arg)) {}

    [[nodiscard]] tagged_variant rebind_for_model() const& {
        return rebind_index(*this);
    }

    void own_for_model() {
        visit([](auto& alt) {
            detail::model_value_rebind_access::own_in_place(alt);
        });
    }

    [[nodiscard]] tagged_variant rebind_for_model() && {
        own_for_model();
        return std::move(*this);
    }

    [[nodiscard]] bool owns_for_model(const void* address) const noexcept {
        return visit([address](const auto& alt) noexcept {
            return detail::model_value_rebind_access::owns(alt, address);
        });
    }

    using variant_type = std::variant<typename case_types::type...>;
    variant_type value_{};
};

}  // namespace ruvia

namespace ruvia::detail {

template <typename variant_type>
struct variant_discriminator;

template <fixed_string discriminator, typename... case_types>
struct variant_discriminator<tagged_variant<discriminator, case_types...>> {
    using variant_type = tagged_variant<discriminator, case_types...>;
    static constexpr std::string_view name = discriminator.view();

    template <std::size_t idx, typename case_type, typename... rest_types>
    [[nodiscard]] static std::optional<variant_type> parse_case_impl(std::string_view tag_text, std::string_view& object_input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool& matched_tag) {
        if (tag_text == case_type::tag.view()) {
            matched_tag = true;
            auto parsed_alt = model_parse_access::parse_value<typename case_type::type>(object_input, depth, string_storage, budget, name);
            if (!parsed_alt) {
                return std::nullopt;
            }
            return variant_type(typename variant_type::empty_tag{}, std::in_place_index<idx>, std::move(*parsed_alt));
        }
        if constexpr (sizeof...(rest_types) > 0) {
            return parse_case_impl<idx + 1, rest_types...>(tag_text, object_input, depth, string_storage, budget, matched_tag);
        } else {
            return std::nullopt;
        }
    }

    [[nodiscard]] static std::optional<variant_type> parse_by_tag(std::string_view tag_text, std::string_view& object_input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool& matched_tag) {
        return parse_case_impl<0, case_types...>(tag_text, object_input, depth, string_storage, budget, matched_tag);
    }
};

template <typename variant_type>
[[nodiscard]] std::optional<variant_type> parse_json_tagged_variant(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue) {
    if (depth > max_json_depth) {
        return std::nullopt;
    }
    auto probe = input;
    skip_json_whitespace(probe);
    if (probe.empty() || probe.front() != '{') {
        return std::nullopt;
    }
    const auto object_begin = probe;
    const auto elem_checkpoint = budget.element_checkpoint();

    constexpr auto disc_name = variant_discriminator<variant_type>::name;
    const model::model_path disc_path(budget.path(), disc_name);

    std::size_t disc_count = 0;
    std::string_view disc_raw_value{};
    const auto consume_key_allocation = [&budget](std::size_t bytes_value, bool first_chunk) noexcept {
        return budget.consume_owned_text_chunk(bytes_value, 1, first_chunk);
    };
    const bool scanned = consume_json_object_fields(probe, depth, [&](std::string_view key, std::string_view& val_cursor) -> bool {
        skip_json_whitespace(val_cursor);
        const auto v_start = val_cursor;
        if (!budget.skip_value(val_cursor, depth + 1)) {
            return false;
        }
        if (key == disc_name) {
            ++disc_count;
            disc_raw_value = v_start.substr(0, v_start.size() - val_cursor.size());
        }
        return true;
    }, consume_key_allocation);
    if (!scanned) {
        return std::nullopt;
    }
    const auto raw_object = object_begin.substr(0, object_begin.size() - probe.size());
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
    if (!tag_token) {
        if (budget.exhausted()) {
            return std::nullopt;
        }
        return reject_discriminator("invalid_type", "must be a string");
    }
    const auto post_scan_elements = budget.element_checkpoint();
    budget.restore_elements(elem_checkpoint);
    const auto tag_text = json_string_text(*tag_token, decoded_tag);
    auto parse_cursor = raw_object;
    bool matched_tag = false;
    auto parsed = variant_discriminator<variant_type>::parse_by_tag(tag_text, parse_cursor, depth, string_storage, budget, matched_tag);
    if (!matched_tag) {
        budget.restore_elements(post_scan_elements);
        return reject_discriminator("one_of", "unknown discriminator tag");
    }
    if (!parsed) {
        return std::nullopt;
    }
    input = probe;
    return parsed;
}

template <typename t_type>
[[nodiscard]] model_parse_result<t_type> parse_json_with_storage(std::string_view body, model_string_storage storage_mode, model_parse_options options) {
    std::vector<validation_issue> issues;
    bool had_recorded_issues = false;
    auto parsed_value = parse_complete_json_value<t_type>(body, storage_mode, options, &issues, &had_recorded_issues);
    if (!parsed_value) {
        if (had_recorded_issues) {
            return model_parse_result<t_type>(make_model_validation_error(false, std::move(issues)));
        }
        return model_parse_result<t_type>(model_parse_error(model_parse_error::code_type::invalid_format, "invalid JSON value", std::move(issues)));
    }
    return finish_model_parse(std::move(*parsed_value), std::move(issues), had_recorded_issues);
}

}  // namespace ruvia::detail

namespace ruvia {

template <typename t_type>
    requires detail::is_model_json_value<t_type>
inline void append_json(std::string& output, const t_type& value) {
    if constexpr (!detail::is_model_scalar<t_type>) {
        output.reserve(output.size() + detail::json_size_hint_value(value) + 1);
    }
    detail::append_json_value(output, value);
}

template <typename t_type>
    requires detail::is_model_json_value<t_type>
[[nodiscard]] inline std::string to_json(const t_type& value) {
    detail::json_wire_sink sink;
    detail::append_json_value(sink, value);
    return std::move(sink).finish();
}

template <typename t_type>
    requires detail::is_model_json_value<t_type>
[[nodiscard]] model_parse_result<t_type> parse_json(std::string_view body, model_parse_options options = {}) {
    return detail::parse_json_with_storage<t_type>(body, detail::model_string_storage::owned, options);
}

// Zero-copy JSON parser: unescaped string fields and json_value/json_object
// slices borrow directly from `body` (`std::string&&` temporaries are rejected
// at compile time via `borrowed_text`).
template <typename t_type>
    requires detail::is_model_json_value<t_type>
[[nodiscard]] model_parse_result<t_type> parse_json_borrowed(borrowed_text body RUVIA_LIFETIMEBOUND, model_parse_options options = {}) {
    return detail::parse_json_with_storage<t_type>(body.view(), detail::model_string_storage::borrowed, options);
}

template <typename model_type, typename token_type>
    requires((detail::is_model<model_type> || detail::is_tagged_variant<model_type>) && (detail::is_ruvia_json_value<token_type> || detail::is_ruvia_json_object<token_type>))
[[nodiscard]] model_parse_result<model_type> from_json(const token_type& value, model_parse_options options = {}) {
    return parse_json<model_type>(value.view(), options);
}

namespace detail {

template <typename t_type>
    requires(is_model_json_value<t_type> && !is_ruvia_json_value<t_type> && !is_ruvia_json_object<t_type>)
struct json_model_codec<t_type> final {
    static void append_wire(json_wire_sink& sink, const t_type& value) {
        append_json_value(sink, value);
    }
    [[nodiscard]] static std::string serialize(const t_type& value) {
        return to_json(value);
    }
    [[nodiscard]] static model_parse_result<t_type> parse(std::string_view text) {
        return parse_json<t_type>(text);
    }
};

}  // namespace detail

}  // namespace ruvia
