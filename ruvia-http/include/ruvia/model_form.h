#pragma once

#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/decimal_text.h"
#include "ruvia/http_header.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_schema.h"
#include "ruvia/model_value.h"
#include "ruvia/url_encoding.h"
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

struct model_form_access final {
    template <typename model_type>
    [[nodiscard]] static model_type parse(const model_input& input, std::vector<validation_issue>* issues = nullptr) {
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

}  // namespace ruvia::detail

namespace ruvia {

template <typename t_type>
    requires detail::is_model<t_type>
[[nodiscard]] model_parse_result<t_type> parse_form(std::string_view body) {
    std::vector<validation_issue> issues;
    auto parsed = detail::model_form_access::parse<t_type>(detail::form_body_input{.body_ = body, .string_storage_ = detail::model_string_storage::owned}, &issues);
    const bool had_elem_issues = !issues.empty();
    return detail::finish_model_parse(std::move(parsed), std::move(issues), had_elem_issues);
}

}  // namespace ruvia
