#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include <tl/expected.hpp>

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
};

struct request_fields_input final {
    std::span<const http_header_view> fields_;
    bool case_insensitive_names_{false};
};

using model_input = std::variant<form_body_input, request_fields_input>;

class form_parse_budget final {
public:
    explicit form_parse_budget(model_parse_options options) :
        elements_(options.max_array_elements_),
        bytes_(options.max_representation_bytes_),
        scanned_tokens_(options.max_scanned_tokens_),
        reject_unknown_fields_(options.reject_unknown_fields_) {
        validate_model_parse_options(options);
    }

    [[nodiscard]] bool can_afford_bytes(std::size_t bytes_value) noexcept {
        if (bytes_value > bytes_) {
            exhausted_ = true;
            return false;
        }
        return true;
    }

    [[nodiscard]] bool consume_bytes(std::size_t bytes_value) noexcept {
        if (bytes_value > bytes_) {
            exhausted_ = true;
            return false;
        }
        bytes_ -= bytes_value;
        return true;
    }

    [[nodiscard]] bool consume_owned_text(std::size_t text_bytes, std::size_t copies = 1) noexcept {
        if (text_bytes > ((std::numeric_limits<std::size_t>::max)() - sizeof(std::string)) / copies) {
            exhausted_ = true;
            return false;
        }
        return consume_bytes(text_bytes * copies + sizeof(std::string));
    }

    [[nodiscard]] bool consume_element() noexcept {
        if (elements_ == 0) {
            exhausted_ = true;
            return false;
        }
        --elements_;
        return true;
    }

    [[nodiscard]] bool consume_scanned_token() noexcept {
        if (scanned_tokens_ == 0) {
            exhausted_ = true;
            return false;
        }
        --scanned_tokens_;
        return true;
    }

    [[nodiscard]] bool rejects_unknown_fields() const noexcept {
        return reject_unknown_fields_;
    }

    void mark_unknown_rejected() noexcept {
        unknown_rejected_ = true;
    }

    [[nodiscard]] bool unknown_rejected() const noexcept {
        return unknown_rejected_;
    }

    [[nodiscard]] bool exhausted() const noexcept {
        return exhausted_;
    }

private:
    std::size_t elements_;
    std::size_t bytes_;
    std::size_t scanned_tokens_;
    bool reject_unknown_fields_{false};
    bool unknown_rejected_{false};
    bool exhausted_{false};
};

struct form_decoded_scan final {
    std::size_t size_{0};
    bool needs_decode_{false};
};

[[nodiscard]] constexpr form_decoded_scan scan_form_decoded(std::string_view input) noexcept {
    form_decoded_scan result{};
    for (std::size_t i = 0; i < input.size(); ++i) {
        if (input[i] == '+') {
            result.needs_decode_ = true;
            ++result.size_;
            continue;
        }
        if (input[i] == '%' && ruvia::decode_percent_byte(input, i).has_value()) {
            result.needs_decode_ = true;
            ++result.size_;
            i += 2;
            continue;
        }
        ++result.size_;
    }
    return result;
}

template <typename visitor_type>
    requires std::predicate<visitor_type&, std::string_view, std::string_view>
[[nodiscard]] bool visit_form_body_fields(std::string_view body, form_parse_budget& budget, visitor_type&& visitor) {
    std::string decoded_name;
    return ruvia::visit_url_encoded_pairs(body, [&budget, &decoded_name, &visitor](std::string_view name, std::string_view value) -> bool {
        const auto scan = scan_form_decoded(name);
        if (!budget.consume_scanned_token() || !budget.can_afford_bytes(scan.size_)) {
            return false;
        }
        if (scan.needs_decode_) {
            name = *ruvia::decode_url_component(name, decoded_name, url_decode_mode::form);
        }
        return std::invoke(visitor, std::move(name), std::move(value));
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

template <typename parse_fn_type>
[[nodiscard]] auto decode_and_parse_form_token(std::string_view input, form_value_encoding encoding, const form_decoded_scan& scan, parse_fn_type&& parse_fn) {
    if (encoding == form_value_encoding::decoded || !scan.needs_decode_) {
        return parse_fn(input);
    }
    std::array<char, 128> inline_buffer;
    if (scan.size_ <= inline_buffer.size()) {
        const auto written = *ruvia::decode_url_bytes(input, inline_buffer, url_decode_mode::form);
        return parse_fn(std::string_view(inline_buffer.data(), written));
    }
    std::string decoded_storage;
    return parse_fn(decode_form_value(input, encoding, decoded_storage));
}

template <typename t_type>
    requires is_form_scalar_or_text<t_type>
[[nodiscard]] std::optional<t_type> parse_form_value(std::string_view input, form_value_encoding encoding, form_parse_budget& budget) {
    using field_type = std::remove_cvref_t<t_type>;
    const auto scan = encoding == form_value_encoding::url_encoded ? scan_form_decoded(input) : form_decoded_scan{.size_ = input.size(), .needs_decode_ = false};
    if (encoding == form_value_encoding::url_encoded && scan.needs_decode_ && !budget.can_afford_bytes(scan.size_)) {
        return std::nullopt;
    }
    if constexpr (std::is_same_v<field_type, bool>) {
        return decode_and_parse_form_token(input, encoding, scan, [](std::string_view s) noexcept {
            return parse_form_bool(s);
        });
    } else if constexpr (is_model_scalar<field_type>) {
        return decode_and_parse_form_token(input, encoding, scan, [](std::string_view s) {
            return parse_form_number<field_type>(s);
        });
    } else if constexpr (is_ruvia_enum<field_type>) {
        return decode_and_parse_form_token(input, encoding, scan, [](std::string_view s) noexcept {
            return try_parse_enum<field_type>(s);
        });
    } else if constexpr (is_ruvia_uuid<field_type>) {
        return decode_and_parse_form_token(input, encoding, scan, [](std::string_view s) noexcept {
            return uuid::try_parse(s);
        });
    } else if constexpr (is_ruvia_decimal<field_type>) {
        return decode_and_parse_form_token(input, encoding, scan, [](std::string_view s) noexcept {
            return decimal::try_parse(s);
        });
    } else if constexpr (is_chrono_timestamp<field_type>) {
        return decode_and_parse_form_token(input, encoding, scan, [](std::string_view s) noexcept {
            return try_parse_rfc3339<typename field_type::duration>(s);
        });
    } else if constexpr (is_civil_date<field_type>) {
        return decode_and_parse_form_token(input, encoding, scan, [](std::string_view s) noexcept {
            return try_parse_civil_date(s);
        });
    } else {
        // Reject input exceeding remaining byte quota before allocating decode scratch.
        if (!budget.consume_owned_text(scan.size_)) {
            return std::nullopt;
        }
        std::string decoded_storage;
        const std::string_view decoded = scan.needs_decode_ ? decode_form_value(input, encoding, decoded_storage) : input;
        if (decoded.find('\0') != std::string_view::npos || !is_valid_utf8(decoded)) {
            return std::nullopt;
        }
        if (decoded.data() != input.data()) {
            field_type value;
            value.assign(std::move(decoded_storage));
            return value;
        }
        return field_type(input);
    }
}

struct model_form_access final {
    template <typename model_type>
    using form_parse_states = std::array<model::parse_slot_state, model::model_access::field_count<model_type>()>;

    template <typename model_type>
    [[nodiscard]] static std::optional<model_type> parse(const model_input& input, model_parse_options options = {}, std::vector<validation_issue>* issues = nullptr, bool* had_parse_issues = nullptr) {
        form_parse_budget budget(options);
        if (!budget.consume_bytes(sizeof(model_type))) {
            return std::nullopt;
        }
        auto value = model::model_access::empty<model_type>();
        if (!materialize_form(value, input, budget, issues, had_parse_issues)) {
            if (issues != nullptr) {
                issues->clear();
            }
            if (had_parse_issues != nullptr) {
                *had_parse_issues = false;
            }
            return std::nullopt;
        }
        return value;
    }

private:
    template <typename model_type>
    static void apply_defaults(model_type& value) {
        visit_model_fields(value, [](const auto&, auto& slot) {
            slot.apply_default();
        });
    }

    [[nodiscard]] static bool record_unknown_form_field(std::string_view key, form_parse_budget& budget, std::vector<validation_issue>* issues) {
        if (!budget.rejects_unknown_fields()) {
            return true;
        }
        const std::size_t key_bytes = (std::min)(key.size(), max_validation_text_bytes);
        if (!budget.consume_bytes(sizeof(validation_issue) + key_bytes)) {
            return false;
        }
        budget.mark_unknown_rejected();
        if (issues != nullptr) {
            const model::model_path root;
            const model::model_path p(root, key);
            issues->push_back(p.make_issue("unknown_field", "is not declared"));
        }
        return true;
    }

    template <typename slot_type>
    [[nodiscard]] static bool bind_form_field_slot(slot_type& slot, model::parse_slot_state& slot_state, std::string_view field_value, form_value_encoding encoding, form_parse_budget& budget, std::vector<validation_issue>* issues) {
        using value_type = typename std::remove_cvref_t<slot_type>::value_type;
        if constexpr (is_ruvia_array<value_type> && is_form_field<value_type>) {
            using elem_type = typename value_type::value_type;
            if (!budget.consume_element()) {
                return false;
            }
            constexpr auto element_bytes = 4 * (sizeof(elem_type) + sizeof(elem_type*));
            if (!budget.consume_bytes(element_bytes)) {
                return false;
            }
            if (slot_state == model::parse_slot_state::invalid_type || slot_state == model::parse_slot_state::element_invalid) {
                return true;
            }
            const std::size_t elem_index = slot.has_value() ? slot.value()->size() : 0;
            auto parsed_elem = parse_form_value<elem_type>(field_value, encoding, budget);
            if (budget.exhausted()) {
                return false;
            }
            if (parsed_elem) {
                slot.ensure().push_back(std::move(*parsed_elem));
                slot.mark_present();
                slot_state = model::parse_slot_state::valid;
                return true;
            }
            if (issues != nullptr) {
                const model::model_path root;
                const model::model_path field_p(root, slot.wire_name());
                const model::model_path item_p(field_p, elem_index);
                issues->push_back(item_p.make_issue("invalid_type", model::expected_type_name<elem_type>()));
                slot_state = model::parse_slot_state::element_invalid;
            } else {
                slot_state = model::parse_slot_state::invalid_type;
            }
            slot.mark_present_without_value();
            return true;
        } else {
            if (slot.is_present()) {
                slot_state = model::parse_slot_state::duplicate;
                slot.mark_present_without_value();
                return true;
            }
            if constexpr (is_form_scalar_or_text<value_type>) {
                auto parsed_value = parse_form_value<value_type>(field_value, encoding, budget);
                if (budget.exhausted()) {
                    return false;
                }
                if (parsed_value) {
                    slot.emplace_parsed(std::move(*parsed_value));
                    slot_state = model::parse_slot_state::valid;
                    return true;
                }
            }
            slot_state = model::parse_slot_state::invalid_type;
            slot.mark_present_without_value();
            return true;
        }
    }

    template <typename model_type>
    [[nodiscard]] static bool bind_form_field(model_type& value, form_parse_states<model_type>& states, std::string_view key, std::string_view field_value, form_value_encoding encoding, form_parse_budget& budget, std::vector<validation_issue>* issues) {
        bool field_result = true;
        const bool matched = model::visit_model_field_by_wire_name(value, model::model_access::schema<model_type>(), key, field_result, [&](auto& slot) -> bool {
            using unwrapped_slot_type = std::remove_cvref_t<decltype(slot)>;
            return bind_form_field_slot(slot, states[unwrapped_slot_type::index], field_value, encoding, budget, issues);
        });
        if (matched) {
            return field_result;
        }
        return record_unknown_form_field(key, budget, issues);
    }

    template <typename model_type>
    [[nodiscard]] static bool bind_form_field_ignore_case(model_type& value, form_parse_states<model_type>& states, std::string_view key, std::string_view field_value, form_parse_budget& budget, std::vector<validation_issue>* issues) {
        bool matched = false;
        bool ok = true;
        visit_model_fields(value, [&](const auto&, auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            if (matched || !slot_type::matches_wire_or_alias(key, true)) {
                return;
            }
            matched = true;
            ok = bind_form_field_slot(slot, states[slot_type::index], field_value, form_value_encoding::decoded, budget, issues);
        });
        if (matched) {
            return ok;
        }
        return record_unknown_form_field(key, budget, issues);
    }

    template <typename model_type>
    [[nodiscard]] static bool materialize_form(model_type& value, const model_input& input, form_parse_budget& budget, std::vector<validation_issue>* issues, bool* had_parse_issues) {
        form_parse_states<model_type> states{};
        if (const auto* body = std::get_if<form_body_input>(&input)) {
            const bool completed = visit_form_body_fields(body->body_, budget, [&value, &states, &budget, issues](std::string_view key, std::string_view field_value) -> bool {
                return bind_form_field(value, states, key, field_value, form_value_encoding::url_encoded, budget, issues);
            });
            if (!completed || budget.exhausted()) {
                return false;
            }
        } else {
            const auto& fields_value = std::get<request_fields_input>(input);
            for (const auto& field : fields_value.fields_) {
                if (!budget.consume_scanned_token()) {
                    return false;
                }
                const bool ok = fields_value.case_insensitive_names_
                    ? bind_form_field_ignore_case(value, states, field.name(), field.value(), budget, issues)
                    : bind_form_field(value, states, field.name(), field.value(), form_value_encoding::decoded, budget, issues);
                if (!ok || budget.exhausted()) {
                    return false;
                }
            }
        }
        bool any_slot_issue = false;
        for (const auto slot_state : states) {
            if (slot_state == model::parse_slot_state::duplicate || slot_state == model::parse_slot_state::invalid_type || slot_state == model::parse_slot_state::element_invalid) {
                any_slot_issue = true;
                break;
            }
        }
        if (had_parse_issues != nullptr) {
            *had_parse_issues = any_slot_issue || budget.unknown_rejected() || (issues != nullptr && !issues->empty());
        }
        if (any_slot_issue) {
            if (issues != nullptr) {
                visit_model_fields(value, [&](const auto&, const auto& slot) {
                    using slot_type = std::remove_cvref_t<decltype(slot)>;
                    const auto slot_state = states[slot_type::index];
                    if (slot_state == model::parse_slot_state::duplicate) {
                        const model::model_path root;
                        const model::model_path p(root, slot.wire_name());
                        issues->push_back(p.make_issue("duplicate", "is duplicated"));
                    } else if (slot_state == model::parse_slot_state::invalid_type) {
                        const model::model_path root;
                        const model::model_path p(root, slot.wire_name());
                        issues->push_back(p.make_issue("invalid_type", model::expected_type_name<typename slot_type::value_type, slot_type::binary_encoding>()));
                    }
                });
            }
            return true;
        }
        if constexpr (model::model_access::has_default<model_type>()) {
            if (!budget.unknown_rejected() && (issues == nullptr || issues->empty()) && model_validation_access::structure_valid(value)) {
                apply_defaults(value);
            }
        }
        return true;
    }
};

}  // namespace ruvia::detail

namespace ruvia {

template <ruvia_model t_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_form(std::string_view body, model_parse_options options = {}) {
    std::vector<validation_issue> issues;
    bool had_parse_issues = false;
    auto parsed = detail::model_form_access::parse<t_type>(detail::form_body_input{.body_ = body}, options, &issues, &had_parse_issues);
    if (!parsed) {
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, "invalid form body"));
    }
    return detail::finish_model_parse(std::move(*parsed), std::move(issues), had_parse_issues);
}

}  // namespace ruvia
