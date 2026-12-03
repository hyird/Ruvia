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
#include "ruvia/http_header.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_schema.h"
#include "ruvia/model_value.h"
#include "ruvia/url_encoding.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

struct form_body_input final {
    std::string_view body_;
    model_string_storage string_storage_{model_string_storage::borrowed};
};

struct request_fields_input final {
    std::span<const http_header_view> fields_;
    bool case_insensitive_names_{false};
};

using model_input = std::variant<form_body_input, request_fields_input>;

template <typename visitor_type>
    requires std::invocable<visitor_type&, std::string_view, std::string_view>
void visit_form_body_fields(std::string_view body, visitor_type&& visitor) {
    auto& visitor_ref = visitor;
    std::string decoded_name;
    (void)ruvia::visit_url_encoded_pairs(body, [&](std::string_view name, std::string_view value) {
        visitor_ref(*ruvia::decode_url_component(name, decoded_name, url_decode_mode::form), value);
    });
}

enum class form_value_encoding : std::uint8_t {
    url_encoded,
    decoded,
};

[[nodiscard]] std::optional<bool> parse_form_bool(std::string_view decoded) noexcept;

template <typename number_type>
[[nodiscard]] std::optional<number_type> parse_form_number(std::string_view decoded) {
    if (decoded.empty()) {
        return std::nullopt;
    }
    number_type parsed_value{};
    if constexpr (std::is_floating_point_v<number_type>) {
        const auto value = detail::parse_decimal_number<number_type>(decoded);
        if (!value || !std::isfinite(*value)) {
            return std::nullopt;
        }
        parsed_value = *value;
    } else {
        const auto integer = parse_integer<number_type>(decoded);
        if (!integer) {
            return std::nullopt;
        }
        parsed_value = *integer;
    }
    return parsed_value;
}

[[nodiscard]] std::string_view decode_form_value(std::string_view input, form_value_encoding encoding, std::string& storage);

template <typename t_type>
    requires is_form_scalar_or_text<t_type>
[[nodiscard]] std::optional<t_type> parse_form_value(std::string_view input, form_value_encoding encoding, model_string_storage string_storage) {
    using field_type = std::remove_cvref_t<t_type>;

    if constexpr (std::is_same_v<field_type, bool>) {
        std::string decoded_storage;
        return parse_form_bool(decode_form_value(input, encoding, decoded_storage));
    } else if constexpr (is_model_scalar<field_type>) {
        std::string decoded_storage;
        return parse_form_number<field_type>(decode_form_value(input, encoding, decoded_storage));
    } else if constexpr (is_ruvia_enum<field_type>) {
        std::string decoded_storage;
        return try_parse_enum<field_type>(decode_form_value(input, encoding, decoded_storage));
    } else if constexpr (is_ruvia_uuid<field_type>) {
        std::string decoded_storage;
        return uuid::try_parse(decode_form_value(input, encoding, decoded_storage));
    } else if constexpr (is_ruvia_decimal<field_type>) {
        std::string decoded_storage;
        return decimal::try_parse(decode_form_value(input, encoding, decoded_storage));
    } else if constexpr (is_chrono_timestamp<field_type>) {
        std::string decoded_storage;
        return try_parse_rfc3339<typename field_type::duration>(decode_form_value(input, encoding, decoded_storage));
    } else if constexpr (is_civil_date<field_type>) {
        std::string decoded_storage;
        return try_parse_civil_date(decode_form_value(input, encoding, decoded_storage));
    } else {
        std::string decoded_storage;
        if (decode_form_value(input, encoding, decoded_storage).data() != input.data()) {
            field_type value;
            value.assign(std::move(decoded_storage));
            return value;
        }
        if (string_storage == model_string_storage::owned) {
            return field_type(input);
        }
        return model_value_factory::make_borrowed_string(input);
    }
}

template <typename t_type, bytes_encoding bin_encoding = bytes_encoding::base64, bool allow_stringified_int64 = false>
[[nodiscard]] std::optional<t_type> parse_json_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue = nullptr);

struct model_parse_access final {
    template <typename model_type>
    [[nodiscard]] static std::optional<model_type> parse_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, std::string_view skip_discriminator = {}) {
        if (depth > max_json_depth) {
            return std::nullopt;
        }
        auto value = model::model_access::empty<model_type>();
        if (!materialize_json(value, input, depth, string_storage, budget, skip_discriminator)) {
            return std::nullopt;
        }
        return value;
    }

    template <typename model_type>
    [[nodiscard]] static model_type parse_form(const model_input& input, std::vector<validation_issue>* issues = nullptr) {
        auto value = model::model_access::empty<model_type>();
        materialize_form(value, input, issues);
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
    [[nodiscard]] static bool visit_json_field(model_type& value, std::string_view key, std::string_view& value_input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, std::string_view skip_discriminator) {
        if (!skip_discriminator.empty() && key == skip_discriminator) {
            return budget.skip_value(value_input, depth + 1);
        }
        bool field_result = true;
        const bool matched = model::visit_model_field_by_wire_name(value, model::model_access::schema<model_type>(), key, field_result, [&](auto& slot) -> bool {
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
        if (budget.rejects_unknown_fields()) {
            const model::model_path unknown_path(budget.path(), key);
            const json_parse_budget::path_scope scope(budget, unknown_path);
            budget.record_unknown_field();
        }
        return budget.skip_value(value_input, depth + 1);
    }

    template <typename model_type>
    static bool materialize_json(model_type& value, std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, std::string_view skip_discriminator) {
        const auto visit_field = [&value, depth, string_storage, &budget, skip_discriminator](std::string_view key, std::string_view& value_input) -> bool {
            return visit_json_field(value, key, value_input, depth, string_storage, budget, skip_discriminator);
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

    template <typename slot_type>
    static void bind_form_field_slot(slot_type& slot, std::string_view field_value, form_value_encoding encoding, model_string_storage string_storage, std::vector<validation_issue>* issues) {
        using value_type = typename std::remove_cvref_t<slot_type>::value_type;
        if constexpr (is_ruvia_array<value_type> && is_form_field<value_type>) {
            using elem_type = typename value_type::value_type;
            if (slot.state() == model_field_state::invalid_type || slot.state() == model_field_state::element_invalid) {
                return;
            }
            const std::size_t elem_index = slot.value() ? slot.value()->size() : 0;
            auto parsed_elem = parse_form_value<elem_type>(field_value, encoding, string_storage);
            if (parsed_elem) {
                slot.ensure().push_back(std::move(*parsed_elem));
                slot.mark_present_parsed();
                return;
            }
            if (issues != nullptr) {
                const model::model_path root;
                const model::model_path field_p(root, slot.wire_name());
                const model::model_path item_p(field_p, elem_index);
                std::string rendered;
                item_p.render(rendered);
                issues->push_back(validation_issue({.field_ = rendered, .code_ = "invalid_type", .message_ = model::expected_type_name<elem_type>()}));
                slot.mark_element_invalid();
            } else {
                slot.mark_invalid_type();
            }
            return;
        }
        if (slot.is_present()) {
            slot.mark_duplicate();
            return;
        }
        if constexpr (is_form_scalar_or_text<value_type>) {
            auto parsed_value = parse_form_value<value_type>(field_value, encoding, string_storage);
            if (parsed_value) {
                model_value_factory::emplace_parsed(slot, std::move(*parsed_value));
                return;
            }
        }
        slot.mark_invalid_type();
    }

    template <typename model_type>
    static void bind_form_field(model_type& value, std::string_view key, std::string_view field_value, form_value_encoding encoding, model_string_storage string_storage, std::vector<validation_issue>* issues) {
        bool field_result = true;
        (void)model::visit_model_field_by_wire_name(value, model::model_access::schema<model_type>(), key, field_result, [&](auto& slot) -> bool {
            bind_form_field_slot(slot, field_value, encoding, string_storage, issues);
            return true;
        });
    }

    template <typename model_type>
    static void bind_form_field_ignore_case(model_type& value, std::string_view key, std::string_view field_value, std::vector<validation_issue>* issues) {
        bool matched = false;
        model::visit_model_fields(value, model::model_access::schema<model_type>(), [&](const auto&, auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            if (matched || !slot_type::matches_wire_or_alias(key, true)) {
                return;
            }
            matched = true;
            bind_form_field_slot(slot, field_value, form_value_encoding::decoded, model_string_storage::borrowed, issues);
        });
    }

    template <typename model_type>
    static void materialize_form(model_type& value, const model_input& input, std::vector<validation_issue>* issues) {
        if (const auto* body = std::get_if<form_body_input>(&input)) {
            visit_form_body_fields(body->body_, [&value, string_storage = body->string_storage_, issues](std::string_view key, std::string_view field_value) {
                bind_form_field(value, key, field_value, form_value_encoding::url_encoded, string_storage, issues);
            });
        } else {
            const auto& fields_value = std::get<request_fields_input>(input);
            for (const auto& field : fields_value.fields_) {
                if (fields_value.case_insensitive_names_) {
                    bind_form_field_ignore_case(value, field.name(), field.value(), issues);
                } else {
                    bind_form_field(value, field.name(), field.value(), form_value_encoding::decoded, model_string_storage::borrowed, issues);
                }
            }
        }
        if constexpr (model::model_access::has_default<model_type>()) {
            if (model_validation_access::structure_valid(value)) {
                apply_defaults(value);
            }
        }
    }
};

template <typename sequence_type>
struct json_sequence_value_traits;

template <typename element_type>
struct json_sequence_value_traits<array<element_type>> {
    using value_type = element_type;

    static void emplace(array<element_type>& value, element_type&& element) {
        model_value_factory::emplace_parsed(value, std::move(element));
    }
};

template <typename element_type>
struct json_sequence_value_traits<boxed_array<element_type>> {
    using value_type = element_type;

    static void emplace(boxed_array<element_type>& value, element_type&& element) {
        model_value_factory::emplace_parsed(value, std::move(element));
    }
};

template <typename sequence_type, bytes_encoding bin_encoding = bytes_encoding::base64>
[[nodiscard]] std::optional<sequence_type> parse_json_sequence_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue) {
    using traits_type = json_sequence_value_traits<std::remove_cvref_t<sequence_type>>;
    using element_type = typename traits_type::value_type;

    sequence_type value;
    std::size_t index = 0;
    bool any_elem_issue = false;
    const bool consumed = consume_json_array_elements(input, depth, [&](std::string_view& element_input) {
        if (!budget.consume_element()) {
            return false;
        }
        constexpr auto element_bytes = 4 * (sizeof(element_type) + sizeof(element_type*));
        if (!budget.consume_bytes(element_bytes)) {
            return false;
        }
        const model::model_path item_path(budget.path(), index++);
        const json_parse_budget::path_scope scope(budget, item_path);
        const auto elem_checkpoint = budget.element_checkpoint();
        bool inner_issue = false;
        auto element = parse_json_value<element_type, bin_encoding>(element_input, depth + 1, string_storage, budget, &inner_issue);
        if (element.has_value()) {
            if (inner_issue) {
                any_elem_issue = true;
            }
            traits_type::emplace(value, std::move(*element));
            return true;
        }
        if (budget.exhausted()) {
            return false;
        }
        if (inner_issue) {
            any_elem_issue = true;
            return true;
        }
        if (!budget.has_issue_sink()) {
            return false;
        }
        budget.restore_elements(elem_checkpoint);
        if (!budget.skip_value(element_input, depth + 1)) {
            return false;
        }
        budget.add_issue(item_path, "invalid_type", model::expected_type_name<element_type, bin_encoding>());
        any_elem_issue = true;
        return true;
    });
    if (!consumed) {
        return std::nullopt;
    }
    if (element_had_issue != nullptr && any_elem_issue) {
        *element_had_issue = true;
    }
    if (any_elem_issue && element_had_issue == nullptr) {
        return std::nullopt;
    }
    return value;
}

template <typename map_type>
[[nodiscard]] std::optional<map_type> parse_json_map_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue) {
    using v_type = typename std::remove_cvref_t<map_type>::mapped_type;
    map_type value;
    bool any_elem_issue = false;
    const auto consume_key_allocation = [&budget](std::size_t bytes_value, bool first_chunk) noexcept {
        return budget.consume_owned_text_chunk(bytes_value, 1, first_chunk);
    };
    const bool consumed = consume_json_object_fields(input, depth, [&](std::string_view key, std::string_view& val_input) -> bool {
        if (!budget.consume_element()) {
            return false;
        }
        constexpr auto entry_bytes = 2 * sizeof(typename map_type::entry_type);
        if (!budget.consume_bytes(entry_bytes)) {
            return false;
        }
        const model::model_path entry_path(budget.path(), key);
        const json_parse_budget::path_scope scope(budget, entry_path);
        if (value.contains(key)) {
            if (!budget.has_issue_sink()) {
                return false;
            }
            if (!budget.skip_value(val_input, depth + 1)) {
                return false;
            }
            budget.add_issue(entry_path, "duplicate", "is duplicated");
            any_elem_issue = true;
            return true;
        }
        const auto elem_checkpoint = budget.element_checkpoint();
        bool inner_issue = false;
        auto parsed_val = parse_json_value<v_type>(val_input, depth + 1, string_storage, budget, &inner_issue);
        if (!parsed_val.has_value()) {
            if (budget.exhausted()) {
                return false;
            }
            if (inner_issue) {
                any_elem_issue = true;
                return true;
            }
            if (!budget.has_issue_sink()) {
                return false;
            }
            budget.restore_elements(elem_checkpoint);
            if (!budget.skip_value(val_input, depth + 1)) {
                return false;
            }
            budget.add_issue(entry_path, "invalid_type", model::expected_type_name<v_type>());
            any_elem_issue = true;
            return true;
        }
        if (inner_issue) {
            any_elem_issue = true;
        }
        if (!budget.consume_owned_text(key.size(), 1)) {
            return false;
        }
        (void)model_value_factory::emplace_parsed_map(value, string(key), std::move(*parsed_val));
        return true;
    }, consume_key_allocation);

    if (!consumed) {
        return std::nullopt;
    }
    if (element_had_issue != nullptr && any_elem_issue) {
        *element_had_issue = true;
    }
    if (any_elem_issue && element_had_issue == nullptr) {
        return std::nullopt;
    }
    return value;
}

template <typename variant_type>
[[nodiscard]] std::optional<variant_type> parse_json_tagged_variant(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue);

template <typename t_type, bytes_encoding bin_encoding, bool allow_stringified_int64>
[[nodiscard]] std::optional<t_type> parse_json_value(std::string_view& input, std::size_t depth, model_string_storage string_storage, json_parse_budget& budget, bool* element_had_issue) {
    using field_type = std::remove_cvref_t<t_type>;
    if (depth > max_json_depth || budget.exhausted()) {
        return std::nullopt;
    }
    auto remaining = input;
    if constexpr (is_ruvia_string<field_type>) {
        if (const auto literal = detail::try_consume_json_literal_string(remaining)) {
            if (string_storage == model_string_storage::borrowed) {
                input = remaining;
                return model_value_factory::make_borrowed_string(*literal);
            }
            if (!budget.consume_owned_text(literal->size(), 1)) {
                return std::nullopt;
            }
            input = remaining;
            return field_type(*literal);
        }
        std::string decoded;
        bool started = false;
        const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
            const bool first = !std::exchange(started, true);
            return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
        });
        if (!token.has_value()) {
            return std::nullopt;
        }
        if (token->encoding() == json_string_encoding::escaped) {
            input = remaining;
            field_type value;
            value.assign(std::move(decoded));
            return value;
        }
        if (string_storage == model_string_storage::borrowed) {
            input = remaining;
            return model_value_factory::make_borrowed_string(token->raw());
        }
        if (!budget.consume_owned_text(token->raw().size(), 1)) {
            return std::nullopt;
        }
        input = remaining;
        return field_type(token->raw());
    } else if constexpr (is_ruvia_bytes<field_type>) {
        std::string decoded;
        bool started = false;
        const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
            const bool first = !std::exchange(started, true);
            return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
        });
        if (!token || (token->encoding() == json_string_encoding::literal && !budget.consume_owned_text(token->raw().size(), 1))) {
            return std::nullopt;
        }
        auto value = decode_model_binary(json_string_text(*token, decoded), bin_encoding);
        if (!value) {
            return std::nullopt;
        }
        input = remaining;
        return value;
    } else if constexpr (is_ruvia_uuid<field_type>) {
        std::string decoded;
        bool started = false;
        const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
            const bool first = !std::exchange(started, true);
            return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
        });
        if (!token) {
            return std::nullopt;
        }
        const auto parsed = uuid::try_parse(json_string_text(*token, decoded));
        if (!parsed) {
            return std::nullopt;
        }
        input = remaining;
        return *parsed;
    } else if constexpr (is_ruvia_decimal<field_type>) {
        skip_json_whitespace(remaining);
        if (!remaining.empty() && remaining.front() == '"') {
            std::string decoded;
            bool started = false;
            const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
                const bool first = !std::exchange(started, true);
                return budget.consume_owned_text_chunk(chunk_bytes, 1, first);
            });
            if (!token) {
                return std::nullopt;
            }
            const auto parsed = decimal::try_parse(json_string_text(*token, decoded));
            if (!parsed) {
                return std::nullopt;
            }
            input = remaining;
            return *parsed;
        }
        const auto num_token = scan_json_number_token(remaining);
        if (num_token.length_ == 0) {
            return std::nullopt;
        }
        const auto parsed = decimal::try_parse(remaining.substr(0, num_token.length_));
        if (!parsed) {
            return std::nullopt;
        }
        remaining.remove_prefix(num_token.length_);
        input = remaining;
        return *parsed;
    } else if constexpr (is_chrono_timestamp<field_type>) {
        std::string decoded;
        bool started = false;
        const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
            const bool first = !std::exchange(started, true);
            return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
        });
        if (!token) {
            return std::nullopt;
        }
        const auto parsed = try_parse_rfc3339<typename field_type::duration>(json_string_text(*token, decoded));
        if (!parsed) {
            return std::nullopt;
        }
        input = remaining;
        return *parsed;
    } else if constexpr (is_civil_date<field_type>) {
        std::string decoded;
        bool started = false;
        const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
            const bool first = !std::exchange(started, true);
            return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
        });
        if (!token) {
            return std::nullopt;
        }
        const auto parsed = try_parse_civil_date(json_string_text(*token, decoded));
        if (!parsed) {
            return std::nullopt;
        }
        input = remaining;
        return *parsed;
    } else if constexpr (is_ruvia_enum<field_type>) {
        std::string decoded;
        bool started = false;
        const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
            const bool first = !std::exchange(started, true);
            return budget.consume_owned_text_chunk(chunk_bytes, 2, first);
        });
        if (!token) {
            return std::nullopt;
        }
        const auto parsed = try_parse_enum<field_type>(json_string_text(*token, decoded));
        if (!parsed) {
            return std::nullopt;
        }
        input = remaining;
        return *parsed;
    } else if constexpr (is_ruvia_json_value<field_type> || is_ruvia_json_object<field_type>) {
        return parse_json_view_value<field_type>(input, depth, string_storage, is_ruvia_json_object<field_type>, budget);
    } else if constexpr (is_ruvia_array<field_type> || is_ruvia_boxed_array<field_type>) {
        auto parsed_value = parse_json_sequence_value<field_type, bin_encoding>(remaining, depth, string_storage, budget, element_had_issue);
        if (!parsed_value.has_value()) {
            return std::nullopt;
        }
        input = remaining;
        return parsed_value;
    } else if constexpr (is_ruvia_map<field_type>) {
        auto parsed_value = parse_json_map_value<field_type>(remaining, depth, string_storage, budget, element_had_issue);
        if (!parsed_value.has_value()) {
            return std::nullopt;
        }
        input = remaining;
        return parsed_value;
    } else if constexpr (is_tagged_variant<field_type>) {
        auto parsed_value = parse_json_tagged_variant<field_type>(remaining, depth, string_storage, budget, element_had_issue);
        if (!parsed_value.has_value()) {
            return std::nullopt;
        }
        input = remaining;
        return parsed_value;
    } else if constexpr (std::is_same_v<field_type, bool>) {
        if (consume_json_literal(remaining, "true")) {
            input = remaining;
            return true;
        }
        if (consume_json_literal(remaining, "false")) {
            input = remaining;
            return false;
        }
        return std::nullopt;
    } else if constexpr (is_model_scalar<field_type>) {
        if constexpr (allow_stringified_int64) {
            skip_json_whitespace(remaining);
            if (!remaining.empty() && remaining.front() == '"') {
                std::string decoded;
                bool started = false;
                const auto token = parse_json_string(remaining, &decoded, [&](std::size_t chunk_bytes) noexcept {
                    const bool first = !std::exchange(started, true);
                    return budget.consume_owned_text_chunk(chunk_bytes, 1, first);
                });
                if (!token) {
                    return std::nullopt;
                }
                const auto parsed_int = parse_integer<field_type>(json_string_text(*token, decoded));
                if (!parsed_int) {
                    return std::nullopt;
                }
                input = remaining;
                return *parsed_int;
            }
        }
        field_type parsed_value{};
        if (!parse_json_number_value(remaining, parsed_value)) {
            return std::nullopt;
        }
        input = remaining;
        return parsed_value;
    } else if constexpr (is_model<field_type>) {
        auto nested = model_parse_access::parse_value<field_type>(remaining, depth, string_storage, budget);
        if (!nested.has_value()) {
            return std::nullopt;
        }
        input = remaining;
        return nested;
    } else {
        static_assert(always_false<field_type>, "RUVIA_MODEL JSON field type is not supported");
    }
}

template <typename t_type>
[[nodiscard]] std::optional<t_type> parse_complete_json_value(std::string_view input, model_string_storage string_storage, model_parse_options options = {}, std::vector<validation_issue>* issues = nullptr, bool* had_recorded_issues = nullptr) {
    json_parse_budget budget(options, issues);
    if (!budget.consume_bytes(sizeof(t_type))) {
        return std::nullopt;
    }
    bool element_had_issue = false;
    auto value = parse_json_value<t_type>(input, 0, string_storage, budget, issues != nullptr ? &element_had_issue : nullptr);
    skip_json_whitespace(input);
    if (!value || !input.empty() || budget.exhausted()) {
        return std::nullopt;
    }
    if (had_recorded_issues != nullptr) {
        *had_recorded_issues = budget.unknown_rejected() || budget.has_recorded_issues() || element_had_issue;
    }
    if (budget.unknown_rejected() && issues == nullptr) {
        return std::nullopt;
    }
    return value;
}

template <typename t_type>
[[nodiscard]] std::optional<t_type> parse_json_document(std::string_view input, model_string_storage string_storage, model_parse_options options = {}) {
    bool had_issues = false;
    auto value = parse_complete_json_value<t_type>(input, string_storage, options, nullptr, &had_issues);
    if (!value || had_issues || !model_validation_access::value_structure_valid(*value)) {
        return std::nullopt;
    }
    return value;
}

struct model_json_access final {
    template <typename model_type>
    [[nodiscard]] static std::size_t size_hint(const model_type& model);

    template <typename model_type, typename output_type>
    static void append(output_type& output, const model_type& model);

    template <typename model_type, typename output_type>
    static void append_members_only(output_type& output, const model_type& model, bool leading_comma_started);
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
        append_json_string(output, to_enum_string(value));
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
void model_json_access::append_members_only(output_type& output, const model_type& value, bool leading_comma_started) {
    model::visit_serialized_fields(value, [&output](const auto& slot, auto kind, bool comma) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        output.append(slot.json_member_key(comma));
        if (kind == model::serialized_field_kind::value) {
            append_json_value<typename slot_type::value_type, slot_type::binary_encoding, slot_type::stringify_int64, slot_type::decimal_number>(output, *slot.value());
        } else {
            output.append(std::string_view("null"));
        }
    }, leading_comma_started);
}

template <typename model_type, typename output_type>
void model_json_access::append(output_type& output, const model_type& value) {
    output.push_back('{');
    append_members_only(output, value, false);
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
        append_json_string(output, tag());
        visit([&output](const auto& alt) {
            detail::model_json_access::append_members_only(output, alt, true);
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
    if (disc_count == 0) {
        if (!budget.has_issue_sink()) {
            return std::nullopt;
        }
        budget.add_issue(disc_path, "required", "is required");
        if (element_had_issue != nullptr) {
            *element_had_issue = true;
        }
        input = probe;
        return variant_type{};
    }
    if (disc_count > 1) {
        if (!budget.has_issue_sink()) {
            return std::nullopt;
        }
        budget.add_issue(disc_path, "duplicate", "is duplicated");
        if (element_had_issue != nullptr) {
            *element_had_issue = true;
        }
        input = probe;
        return variant_type{};
    }
    std::string decoded_tag;
    bool tag_started = false;
    auto tag_cursor = disc_raw_value;
    const auto tag_token = parse_json_string(tag_cursor, &decoded_tag, [&](std::size_t bytes_value) noexcept {
        const bool first_chunk = !std::exchange(tag_started, true);
        return budget.consume_owned_text_chunk(bytes_value, 1, first_chunk);
    });
    if (!tag_token) {
        if (budget.exhausted() || !budget.has_issue_sink()) {
            return std::nullopt;
        }
        budget.add_issue(disc_path, "invalid_type", "must be a string");
        if (element_had_issue != nullptr) {
            *element_had_issue = true;
        }
        input = probe;
        return variant_type{};
    }
    const auto post_scan_elements = budget.element_checkpoint();
    budget.restore_elements(elem_checkpoint);
    const auto tag_text = json_string_text(*tag_token, decoded_tag);
    auto parse_cursor = raw_object;
    bool matched_tag = false;
    auto parsed = variant_discriminator<variant_type>::parse_by_tag(tag_text, parse_cursor, depth, string_storage, budget, matched_tag);
    if (!matched_tag) {
        budget.restore_elements(post_scan_elements);
        if (!budget.has_issue_sink()) {
            return std::nullopt;
        }
        budget.add_issue(disc_path, "one_of", "unknown discriminator tag");
        if (element_had_issue != nullptr) {
            *element_had_issue = true;
        }
        input = probe;
        return variant_type{};
    }
    if (!parsed) {
        return std::nullopt;
    }
    input = probe;
    return parsed;
}

[[nodiscard]] model_parse_error make_model_validation_error(bool structure_valid, std::vector<validation_issue>&& issues);

template <typename t_type>
[[nodiscard]] model_parse_result<t_type> finish_model_parse(t_type&& value, std::vector<validation_issue>&& parse_issues = {}, bool force_invalid_format = false) {
    validator checks;
    bool structure_valid = !force_invalid_format && parse_issues.empty();
    if constexpr (model_validation_access::contains_model<t_type>()) {
        if (!model_validation_access::validate_value(value, checks)) {
            structure_valid = false;
        }
    }
    checks.prepend_issues(std::move(parse_issues));
    if (!checks.ok()) {
        return model_parse_result<t_type>(make_model_validation_error(structure_valid, std::move(checks).take_issues()));
    }
    return model_parse_result<t_type>(std::move(value));
}

template <typename t_type>
[[nodiscard]] model_parse_result<t_type> parse_json_with_storage(std::string_view body, model_string_storage storage_mode, model_parse_options options) {
    std::vector<validation_issue> issues;
    bool had_recorded_issues = false;
    auto parsed_value = parse_complete_json_value<t_type>(body, storage_mode, options, &issues, &had_recorded_issues);
    if (!parsed_value) {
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
    requires detail::is_model<t_type>
[[nodiscard]] model_parse_result<t_type> parse_form(std::string_view body) {
    std::vector<validation_issue> issues;
    auto parsed = detail::model_parse_access::parse_form<t_type>(detail::form_body_input{.body_ = body, .string_storage_ = detail::model_string_storage::owned}, &issues);
    const bool had_elem_issues = !issues.empty();
    return detail::finish_model_parse(std::move(parsed), std::move(issues), had_elem_issues);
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

template <typename t_type>
    requires detail::is_model_field<t_type>
[[nodiscard]] inline std::optional<t_type> json_value::get() const& {
    auto parsed_value = detail::parse_json_document<t_type>(view(), detail::model_string_storage::borrowed);
    if (!parsed_value) {
        return std::nullopt;
    }
    if constexpr (detail::model_validation_access::contains_model<t_type>()) {
        if (!detail::model_validation_access::value_rules_valid(*parsed_value)) {
            return std::nullopt;
        }
    }
    return parsed_value;
}

template <typename t_type>
    requires detail::is_model_field<t_type>
[[nodiscard]] inline json_field_lookup<t_type> json_object::get(std::string_view field) const& {
    const auto match = detail::find_json_member(view(), field);
    if (match.status_ != unique_lookup_status::found) {
        return json_field_lookup<t_type>(match.status_);
    }
    auto parsed_value = detail::parse_json_document<t_type>(match.value_, detail::model_string_storage::borrowed);
    if (parsed_value) {
        if constexpr (detail::model_validation_access::contains_model<t_type>()) {
            if (!detail::model_validation_access::value_rules_valid(*parsed_value)) {
                parsed_value.reset();
            }
        }
    }
    return json_field_lookup<t_type>(std::move(parsed_value));
}

template <typename t_type>
    requires detail::is_model_field<t_type>
[[nodiscard]] inline json_field_lookup<t_type> json_value::get(std::string_view field) const& {
    if (!is_object()) {
        return json_field_lookup<t_type>(unique_lookup_status::absent);
    }
    const auto match = detail::find_json_member(view(), field);
    if (match.status_ != unique_lookup_status::found) {
        return json_field_lookup<t_type>(match.status_);
    }
    auto parsed_value = detail::parse_json_document<t_type>(match.value_, detail::model_string_storage::borrowed);
    if (parsed_value) {
        if constexpr (detail::model_validation_access::contains_model<t_type>()) {
            if (!detail::model_validation_access::value_rules_valid(*parsed_value)) {
                parsed_value.reset();
            }
        }
    }
    return json_field_lookup<t_type>(std::move(parsed_value));
}

namespace detail {

template <typename t_type>
    requires(is_model_json_value<t_type> && !is_ruvia_json_value<t_type> && !is_ruvia_json_object<t_type>)
struct json_model_codec<t_type> final {
    [[nodiscard]] static std::string serialize(const t_type& value) {
        return to_json(value);
    }
    [[nodiscard]] static model_parse_result<t_type> parse(std::string_view text) {
        return parse_json<t_type>(text);
    }
};

}  // namespace detail

}  // namespace ruvia
