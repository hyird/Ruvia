#pragma once

#include <algorithm>
#include <array>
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
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/decimal_text.h"
#include "ruvia/http_header.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_containers.h"
#include "ruvia/model_schema.h"
#include "ruvia/model_wire_dispatch.h"
#include "ruvia/url_encoding.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

template <typename t_type>
inline constexpr bool is_form_scalar_or_text = is_ruvia_string<t_type> || is_model_scalar<t_type> || is_ruvia_enum<t_type> || is_ruvia_uuid<t_type> || is_ruvia_decimal<t_type> || is_chrono_timestamp<t_type> || is_civil_date<t_type>;

template <typename t_type>
inline constexpr bool is_form_field = is_form_scalar_or_text<t_type> || (is_ruvia_array<t_type> && [] {
    if constexpr (is_ruvia_array<t_type>) {
        return is_form_scalar_or_text<typename std::remove_cvref_t<t_type>::value_type>;
    }
    return false;
}());

struct request_fields_input final {
    std::span<const http_header_view> fields_;
    bool case_insensitive_names_{false};
};

struct form_decode_buffer final {
    std::array<char, 128> bytes_;
    std::string overflow_;
};

class form_parse_budget final {
public:
    explicit form_parse_budget(model_parse_options options) noexcept :
        elements_(options.max_array_elements_),
        bytes_(options.max_representation_bytes_),
        scanned_tokens_(options.max_scanned_tokens_),
        reject_unknown_fields_(options.reject_unknown_fields_) {}

    // Only transformed components need scratch. The result borrows the buffer
    // until its next decode; literal components keep borrowing the request.
    [[nodiscard]] std::optional<std::string_view> decode(std::string_view input, form_decode_buffer& buffer);

    [[nodiscard]] bool can_afford_bytes(std::size_t bytes_value) noexcept {
        if (bytes_value > bytes_) {
            exhausted_ = true;
            return false;
        }
        return true;
    }

    [[nodiscard]] bool consume_bytes(std::size_t bytes_value) noexcept {
        if (!can_afford_bytes(bytes_value)) {
            return false;
        }
        bytes_ -= bytes_value;
        return true;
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

    [[nodiscard]] bool exhausted() const noexcept {
        return exhausted_;
    }

private:
    std::size_t elements_;
    std::size_t bytes_;
    std::size_t scanned_tokens_;
    bool reject_unknown_fields_{false};
    bool exhausted_{false};
};

enum class form_value_encoding : std::uint8_t {
    url_encoded,
    decoded,
};

[[nodiscard]] std::optional<bool> parse_request_bool(std::string_view decoded) noexcept;

template <typename field_type>
    requires is_form_scalar_or_text<field_type>
[[nodiscard]] std::optional<field_type> parse_form_value(std::string_view input, form_value_encoding encoding, form_parse_budget& budget) {
    if constexpr (is_ruvia_string<field_type>) {
        if (!budget.consume_bytes(sizeof(std::string))) {
            return std::nullopt;
        }
    }
    form_decode_buffer buffer;
    if (encoding == form_value_encoding::url_encoded) {
        const auto decoded = budget.decode(input, buffer);
        if (!decoded) {
            return std::nullopt;
        }
        input = *decoded;
    }
    if constexpr (is_ruvia_string<field_type>) {
        if (!budget.consume_bytes(input.size()) || input.find('\0') != std::string_view::npos || !is_valid_utf8(input)) {
            return std::nullopt;
        }
        if (!buffer.overflow_.empty()) {
            return field_type(std::move(buffer.overflow_));
        }
        return field_type(input);
    } else if constexpr (std::same_as<field_type, bool>) {
        return parse_request_bool(input);
    } else if constexpr (is_model_integer<field_type>) {
        return parse_integer<field_type>(input);
    } else if constexpr (is_model_floating<field_type>) {
        const auto value = parse_decimal_number<field_type>(input);
        if (!value || !std::isfinite(*value)) {
            return std::nullopt;
        }
        return value;
    } else if constexpr (is_ruvia_enum<field_type>) {
        return try_parse_enum<field_type>(input);
    } else if constexpr (is_ruvia_uuid<field_type>) {
        return uuid::try_parse(input);
    } else if constexpr (is_ruvia_decimal<field_type>) {
        return decimal::try_parse(input);
    } else if constexpr (is_chrono_timestamp<field_type>) {
        return try_parse_rfc3339<typename field_type::duration>(input);
    } else if constexpr (is_civil_date<field_type>) {
        return try_parse_civil_date(input);
    }
}

template <ruvia_model model_type>
class form_model_parser final {
public:
    // Both the public parser and the request readers validate options at entry.
    template <typename input_type>
    [[nodiscard]] static tl::expected<model_type, model_parse_error> parse(input_type input, model_parse_options options) {
        if (options.max_representation_bytes_ >= sizeof(model_type)) {
            options.max_representation_bytes_ -= sizeof(model_type);
            form_model_parser parser(options);
            if (parser.read(input)) {
                return parser.finish();
            }
        }
        constexpr std::string_view message = std::same_as<input_type, std::string_view> ? "invalid form body" : "request field quota exceeded";
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, message));
    }

private:
    explicit form_model_parser(model_parse_options options) :
        budget_(options) {}

    [[nodiscard]] bool read(std::string_view body) {
        form_decode_buffer names;
        return visit_url_encoded_pairs(body, [this, &names](std::string_view name, std::string_view value) {
            if (!budget_.consume_scanned_token()) {
                return false;
            }
            const auto decoded = budget_.decode(name, names);
            if (!decoded || !budget_.can_afford_bytes(decoded->size())) {
                return false;
            }
            return bind(*decoded, value, form_value_encoding::url_encoded);
        });
    }

    [[nodiscard]] bool read(request_fields_input input) {
        for (const auto& field : input.fields_) {
            if (!budget_.consume_scanned_token()) {
                return false;
            }
            const bool ok = input.case_insensitive_names_
                ? bind_header(field.name(), field.value())
                : bind(field.name(), field.value(), form_value_encoding::decoded);
            if (!ok) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] bool record_unknown(std::string_view key) {
        if (!budget_.rejects_unknown_fields()) {
            return true;
        }
        const auto key_bytes = (std::min)(key.size(), max_validation_text_bytes);
        if (!budget_.consume_bytes(sizeof(validation_issue) + key_bytes)) {
            return false;
        }
        const model::model_path root;
        const model::model_path path(root, key);
        issues_.push_back(path.make_issue("unknown_field", "is not declared"));
        return true;
    }

    template <typename slot_type>
    [[nodiscard]] bool bind_slot(slot_type& slot, std::string_view field_value, form_value_encoding encoding) {
        using value_type = typename slot_type::value_type;
        if constexpr (is_ruvia_array<value_type> && is_form_field<value_type>) {
            using elem_type = typename value_type::value_type;
            constexpr auto element_bytes = 4 * (sizeof(elem_type) + sizeof(elem_type*));
            if (!budget_.consume_element() || !budget_.consume_bytes(element_bytes)) {
                return false;
            }
            // An array marked present without a value already reported its
            // first bad element. Subsequent occurrences still count above.
            if (slot.is_present() && !slot.has_value()) {
                return true;
            }
            const std::size_t elem_index = slot.has_value() ? slot.value()->size() : 0;
            auto parsed_elem = parse_form_value<elem_type>(field_value, encoding, budget_);
            if (budget_.exhausted()) {
                return false;
            }
            if (parsed_elem) {
                slot.ensure().push_back(std::move(*parsed_elem));
                slot.mark_present();
                return true;
            }
            const model::model_path root;
            const model::model_path field_p(root, slot.wire_name());
            const model::model_path item_p(field_p, elem_index);
            issues_.push_back(item_p.make_issue("invalid_type", model::expected_type_name<elem_type>()));
        } else {
            const bool duplicate = slot.is_present();
            if constexpr (is_form_scalar_or_text<value_type>) {
                if (!duplicate) {
                    auto parsed_value = parse_form_value<value_type>(field_value, encoding, budget_);
                    if (budget_.exhausted()) {
                        return false;
                    }
                    if (parsed_value) {
                        slot.emplace_parsed(std::move(*parsed_value));
                        return true;
                    }
                }
            }
            if (!scalar_errors_) {
                scalar_errors_.emplace();
            }
            (*scalar_errors_)[slot_type::index] = duplicate ? model::parse_slot_state::duplicate : model::parse_slot_state::invalid_type;
        }
        slot.mark_present_without_value();
        return true;
    }

    [[nodiscard]] bool bind(std::string_view key, std::string_view field_value, form_value_encoding encoding) {
        bool result = true;
        const bool matched = model::visit_model_field_by_wire_name(value_, model::model_access::schema<model_type>(), key, result, [&](auto& slot) {
            return bind_slot(slot, field_value, encoding);
        });
        return matched ? result : record_unknown(key);
    }

    [[nodiscard]] bool bind_header(std::string_view key, std::string_view field_value) {
        bool matched = false;
        bool result = true;
        visit_model_fields(value_, [&](const auto&, auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            if (!matched && slot_type::matches_wire_or_alias(key, true)) {
                matched = true;
                result = bind_slot(slot, field_value, form_value_encoding::decoded);
            }
        });
        return matched ? result : record_unknown(key);
    }

    [[nodiscard]] tl::expected<model_type, model_parse_error> finish() {
        // Report scalar errors in schema order, after duplicate keys have
        // superseded earlier conversions. Array errors already carry an index.
        if (scalar_errors_) {
            visit_model_fields(value_, [&](const auto&, const auto& slot) {
                using slot_type = std::remove_cvref_t<decltype(slot)>;
                const auto state = (*scalar_errors_)[slot_type::index];
                if (state == model::parse_slot_state::duplicate || state == model::parse_slot_state::invalid_type) {
                    const model::model_path root;
                    const model::model_path path(root, slot.wire_name());
                    if (state == model::parse_slot_state::duplicate) {
                        issues_.push_back(path.make_issue("duplicate", "is duplicated"));
                    } else {
                        issues_.push_back(path.make_issue("invalid_type", model::expected_type_name<typename slot_type::value_type, slot_type::binary_encoding>()));
                    }
                }
            });
        }
        if constexpr (model::model_access::has_default<model_type>()) {
            if (issues_.empty() && model_validation_access::structure_valid(value_)) {
                visit_model_fields(value_, [](const auto&, auto& slot) {
                    slot.apply_default();
                });
            }
        }
        return finish_model_parse(std::move(value_), std::move(issues_));
    }

    form_parse_budget budget_;
    model_type value_ = model::model_access::empty<model_type>();
    std::optional<std::array<model::parse_slot_state, model::model_access::field_count<model_type>()>> scalar_errors_;
    std::vector<validation_issue> issues_;
};

}  // namespace ruvia::detail

namespace ruvia {

template <ruvia_model t_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_form(std::string_view body, model_parse_options options = {}) {
    detail::validate_model_parse_options(options);
    return detail::form_model_parser<t_type>::parse(body, options);
}

}  // namespace ruvia
