#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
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
#include "ruvia/detail/model_wire_dispatch.h"
#include "ruvia/http_header.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_containers.h"
#include "ruvia/model_schema.h"
#include "ruvia/url_encoding.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

template <typename t_type>
inline constexpr bool is_form_scalar_or_text = is_ruvia_string<t_type> || is_model_scalar<t_type> || is_ruvia_bytes<t_type> || is_ruvia_enum<t_type> || is_ruvia_uuid<t_type> || is_ruvia_decimal<t_type> || is_chrono_timestamp<t_type> || is_civil_date<t_type>;

template <typename t_type>
inline constexpr bool is_form_field = is_form_scalar_or_text<t_type> || (is_ruvia_array<t_type> && [] {
    if constexpr (is_ruvia_array<t_type>) {
        return is_form_scalar_or_text<typename std::remove_cvref_t<t_type>::value_type>;
    }
    return false;
}());

template <typename t_type, typename... ancestors>
[[nodiscard]] consteval bool is_form_parsable_value_fn() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    if constexpr (is_form_scalar_or_text<value_type>) {
        return true;
    } else if constexpr (is_ruvia_array<value_type> || is_ruvia_boxed_array<value_type>) {
        return is_form_parsable_value_fn<typename value_type::value_type, ancestors...>();
    } else if constexpr (is_ruvia_map<value_type>) {
        return is_form_parsable_value_fn<typename value_type::mapped_type, ancestors...>();
    } else if constexpr (is_model<value_type>) {
        if constexpr ((std::same_as<value_type, ancestors> || ...)) {
            return true;
        } else {
            return []<typename... fields>(model_schema<fields...>) {
                return (is_form_parsable_value_fn<typename fields::value_type, ancestors..., value_type>() && ...);
            }(typename value_type::ruvia_model_schema_type{});
        }
    } else {
        return false;
    }
}

template <typename model_type>
concept is_form_parsable_model = ruvia_model<model_type> && model_input_field<model_type> && is_form_parsable_value_fn<std::remove_cvref_t<model_type>>();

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
        reject_unknown_fields_(options.reject_unknown_fields_),
        bracket_notation_(options.bracket_notation_) {}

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
        return consume_elements(1);
    }

    [[nodiscard]] bool consume_elements(std::size_t count) noexcept {
        if (count > elements_) {
            exhausted_ = true;
            return false;
        }
        elements_ -= count;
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

    [[nodiscard]] bool bracket_notation() const noexcept {
        return bracket_notation_;
    }

    [[nodiscard]] bool exhausted() const noexcept {
        return exhausted_;
    }

private:
    std::size_t elements_;
    std::size_t bytes_;
    std::size_t scanned_tokens_;
    bool reject_unknown_fields_{false};
    bool bracket_notation_{false};
    bool exhausted_{false};
};

struct form_bracket_node final {
    struct member final {
        std::string key_;
        std::unique_ptr<form_bracket_node> value_;
    };

    using scalar_list = std::vector<std::string>;
    using object_entries = std::vector<member>;
    using array_entries = std::vector<std::unique_ptr<form_bracket_node>>;

    std::variant<std::monostate, scalar_list, object_entries, array_entries> storage_{};

    [[nodiscard]] bool is_empty() const noexcept {
        return std::holds_alternative<std::monostate>(storage_);
    }
    [[nodiscard]] const scalar_list* as_scalars() const noexcept {
        return std::get_if<scalar_list>(&storage_);
    }
    [[nodiscard]] const object_entries* as_object() const noexcept {
        return std::get_if<object_entries>(&storage_);
    }
    [[nodiscard]] const array_entries* as_array() const noexcept {
        return std::get_if<array_entries>(&storage_);
    }
};

enum class form_value_encoding : std::uint8_t {
    url_encoded,
    decoded,
};

[[nodiscard]] bool insert_form_bracket_entry(form_bracket_node& root, std::string_view key, std::string_view value, form_value_encoding encoding, form_parse_budget& budget, bool case_insensitive_root = false);

[[nodiscard]] std::optional<bool> parse_request_bool(std::string_view decoded) noexcept;

template <typename field_type, bytes_encoding bin_encoding = bytes_encoding::base64>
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
    } else if constexpr (is_ruvia_bytes<field_type>) {
        if (!budget.consume_bytes(sizeof(std::vector<std::byte>) + input.size())) {
            return std::nullopt;
        }
        return decode_model_binary(input, bin_encoding);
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
        bool exhausted = options.max_representation_bytes_ < sizeof(model_type);
        if (!exhausted) {
            options.max_representation_bytes_ -= sizeof(model_type);
            form_model_parser parser(options);
            if (parser.read(input)) {
                return parser.finish();
            }
            exhausted = parser.budget_.exhausted();
        }
        const std::string_view message = std::same_as<input_type, std::string_view>
            ? (exhausted ? std::string_view("form body quota exceeded") : std::string_view("invalid form body"))
            : (exhausted ? std::string_view("request field quota exceeded") : std::string_view("invalid request fields"));
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, message));
    }

private:
    explicit form_model_parser(model_parse_options options) :
        budget_(options) {}

    [[nodiscard]] bool read(std::string_view body) {
        if (budget_.bracket_notation()) {
            form_bracket_node root;
            form_decode_buffer names;
            const bool built = visit_url_encoded_pairs(body, [this, &root, &names](std::string_view name, std::string_view value) {
                if (!budget_.consume_scanned_token()) {
                    return false;
                }
                const auto decoded = budget_.decode(name, names);
                if (!decoded || !budget_.can_afford_bytes(decoded->size())) {
                    return false;
                }
                return insert_form_bracket_entry(root, *decoded, value, form_value_encoding::url_encoded, budget_);
            });
            if (!built) {
                return false;
            }
            const model_path root_path;
            return bind_bracket_model(root, value_, root_path, false, 0);
        }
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
        if (budget_.bracket_notation()) {
            form_bracket_node root;
            for (const auto& field : input.fields_) {
                if (!budget_.consume_scanned_token()) {
                    return false;
                }
                if (!insert_form_bracket_entry(root, field.name(), field.value(), form_value_encoding::decoded, budget_, input.case_insensitive_names_)) {
                    return false;
                }
            }
            const model_path root_path;
            return bind_bracket_model(root, value_, root_path, input.case_insensitive_names_, 0);
        }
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

    [[nodiscard]] bool record_unknown(const model_path& prefix, std::string_view key) {
        if (!budget_.rejects_unknown_fields()) {
            return true;
        }
        const auto key_bytes = (std::min)(key.size(), max_validation_text_bytes);
        if (!budget_.consume_bytes(sizeof(validation_issue) + key_bytes)) {
            return false;
        }
        const model_path path(prefix, key);
        issues_.push_back(path.make_issue("unknown_field", "is not declared"));
        return true;
    }

    [[nodiscard]] bool record_unknown(std::string_view key) {
        const model_path root;
        return record_unknown(root, key);
    }

    template <typename value_type, bytes_encoding bin_encoding>
    [[nodiscard]] bool parse_bracket_value(const form_bracket_node& node, std::optional<value_type>& out, const model_path& path, std::size_t depth) {
        if (depth > max_json_depth) {
            return false;
        }
        if constexpr (is_form_scalar_or_text<value_type>) {
            const auto* scalars = node.as_scalars();
            if (!scalars || scalars->empty()) {
                issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, bin_encoding>()));
                return true;
            }
            if (scalars->size() > 1) {
                issues_.push_back(path.make_issue("duplicate", "is duplicated"));
                return true;
            }
            auto parsed = parse_form_value<value_type, bin_encoding>((*scalars)[0], form_value_encoding::decoded, budget_);
            if (budget_.exhausted()) {
                return false;
            }
            if (!parsed) {
                issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, bin_encoding>()));
                return true;
            }
            out.emplace(std::move(*parsed));
            return true;
        } else if constexpr (is_ruvia_array<value_type> || is_ruvia_boxed_array<value_type>) {
            using elem_type = typename value_type::value_type;
            constexpr auto element_bytes = 4 * (sizeof(elem_type) + sizeof(elem_type*));
            value_type array;
            bool ok = true;
            if (const auto* items = node.as_array()) {
                std::size_t out_index = 0;
                for (const auto& item : *items) {
                    if (!item || item->is_empty()) {
                        continue;
                    }
                    if (!budget_.consume_element() || !budget_.consume_bytes(element_bytes)) {
                        return false;
                    }
                    const model_path item_path(path, out_index++);
                    std::optional<elem_type> parsed_elem;
                    if (!parse_bracket_value<elem_type, bin_encoding>(*item, parsed_elem, item_path, depth + 1)) {
                        return false;
                    }
                    if (parsed_elem) {
                        array.push_back(std::move(*parsed_elem));
                    } else {
                        ok = false;
                    }
                }
            } else if (const auto* scalars = node.as_scalars()) {
                if constexpr (is_form_scalar_or_text<elem_type> || is_ruvia_bytes<elem_type>) {
                    for (std::size_t i = 0; i < scalars->size(); ++i) {
                        if (!budget_.consume_element() || !budget_.consume_bytes(element_bytes)) {
                            return false;
                        }
                        form_bracket_node leaf;
                        leaf.storage_.emplace<form_bracket_node::scalar_list>().push_back((*scalars)[i]);
                        const model_path item_path(path, i);
                        std::optional<elem_type> parsed_elem;
                        if (!parse_bracket_value<elem_type, bin_encoding>(leaf, parsed_elem, item_path, depth + 1)) {
                            return false;
                        }
                        if (parsed_elem) {
                            array.push_back(std::move(*parsed_elem));
                        } else {
                            ok = false;
                        }
                    }
                } else {
                    issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, bin_encoding>()));
                    return true;
                }
            } else {
                issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, bin_encoding>()));
                return true;
            }
            if (ok) {
                out.emplace(std::move(array));
            }
            return true;
        } else if constexpr (is_ruvia_map<value_type>) {
            using mapped_type = typename value_type::mapped_type;
            constexpr auto entry_bytes = 2 * sizeof(typename value_type::value_type);
            value_type map_value;
            bool ok = true;
            if (const auto* entries = node.as_object()) {
                for (const auto& entry : *entries) {
                    if (!entry.value_ || entry.value_->is_empty()) {
                        continue;
                    }
                    if (!budget_.consume_element() || !budget_.consume_bytes(entry_bytes + entry.key_.size())) {
                        return false;
                    }
                    if (entry.key_.find('\0') != std::string::npos || !is_valid_utf8(entry.key_)) {
                        return false;
                    }
                    const model_path entry_path(path, entry.key_);
                    std::optional<mapped_type> parsed_elem;
                    if (!parse_bracket_value<mapped_type, bin_encoding>(*entry.value_, parsed_elem, entry_path, depth + 1)) {
                        return false;
                    }
                    if (parsed_elem) {
                        map_value.insert_or_assign(entry.key_, std::move(*parsed_elem));
                    } else {
                        ok = false;
                    }
                }
            } else if (const auto* items = node.as_array()) {
                for (std::size_t i = 0; i < items->size(); ++i) {
                    if (!(*items)[i] || (*items)[i]->is_empty()) {
                        continue;
                    }
                    const auto key_text = std::to_string(i);
                    if (!budget_.consume_element() || !budget_.consume_bytes(entry_bytes + key_text.size())) {
                        return false;
                    }
                    const model_path entry_path(path, key_text);
                    std::optional<mapped_type> parsed_elem;
                    if (!parse_bracket_value<mapped_type, bin_encoding>(*(*items)[i], parsed_elem, entry_path, depth + 1)) {
                        return false;
                    }
                    if (parsed_elem) {
                        map_value.insert_or_assign(key_text, std::move(*parsed_elem));
                    } else {
                        ok = false;
                    }
                }
            } else {
                issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, bin_encoding>()));
                return true;
            }
            if (ok) {
                out.emplace(std::move(map_value));
            }
            return true;
        } else if constexpr (is_model<value_type>) {
            if (!node.as_object()) {
                issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, bin_encoding>()));
                return true;
            }
            if (!budget_.consume_bytes(sizeof(value_type))) {
                return false;
            }
            auto nested = model_access::empty<value_type>();
            const auto before_issues = issues_.size();
            if (!bind_bracket_model(node, nested, path, false, depth + 1)) {
                return false;
            }
            if constexpr (model_access::has_default<value_type>()) {
                if (issues_.size() == before_issues && model_validation_access::structure_valid(nested)) {
                    visit_model_fields(nested, [](const auto&, auto& slot) {
                        slot.apply_default();
                    });
                }
            }
            out.emplace(std::move(nested));
            return true;
        } else {
            issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, bin_encoding>()));
            return true;
        }
    }

    template <typename nested_model_type>
    [[nodiscard]] bool bind_bracket_model(const form_bracket_node& object_node, nested_model_type& target, const model_path& prefix, bool case_insensitive, std::size_t depth) {
        const auto* entries = object_node.as_object();
        if (!entries) {
            return true;
        }
        for (const auto& entry : *entries) {
            if (!entry.value_ || entry.value_->is_empty()) {
                continue;
            }
            bool result = true;
            bool matched = false;
            auto bind_target_slot = [&](auto& slot) -> bool {
                using slot_type = std::remove_cvref_t<decltype(slot)>;
                using field_value_type = typename slot_type::value_type;
                const model_path field_path(prefix, slot.wire_name());
                if (slot.is_present()) {
                    issues_.push_back(field_path.make_issue("duplicate", "is duplicated"));
                    slot.mark_present_without_value();
                    return true;
                }
                std::optional<field_value_type> parsed_value;
                if (!parse_bracket_value<field_value_type, slot_type::binary_encoding>(*entry.value_, parsed_value, field_path, depth + 1)) {
                    return false;
                }
                if (parsed_value) {
                    slot.emplace_parsed(std::move(*parsed_value));
                } else {
                    slot.mark_present_without_value();
                }
                return true;
            };
            if (case_insensitive) {
                visit_model_fields(target, [&](const auto&, auto& slot) {
                    using slot_type = std::remove_cvref_t<decltype(slot)>;
                    if (!matched && slot_type::matches_wire_or_alias(entry.key_, true)) {
                        matched = true;
                        result = bind_target_slot(slot);
                    }
                });
            } else {
                matched = visit_model_field_by_wire_name(target, model_access::schema<nested_model_type>(), entry.key_, result, bind_target_slot);
            }
            if (!(matched ? result : record_unknown(prefix, entry.key_))) {
                return false;
            }
        }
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
            auto parsed_elem = parse_form_value<elem_type, slot_type::binary_encoding>(field_value, encoding, budget_);
            if (budget_.exhausted()) {
                return false;
            }
            if (parsed_elem) {
                slot.ensure().push_back(std::move(*parsed_elem));
                slot.mark_present();
                return true;
            }
            const model_path root;
            const model_path field_p(root, slot.wire_name());
            const model_path item_p(field_p, elem_index);
            issues_.push_back(item_p.make_issue("invalid_type", expected_type_name<elem_type, slot_type::binary_encoding>()));
        } else {
            const bool duplicate = slot.is_present();
            if constexpr (is_form_scalar_or_text<value_type>) {
                if (!duplicate) {
                    auto parsed_value = parse_form_value<value_type, slot_type::binary_encoding>(field_value, encoding, budget_);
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
            (*scalar_errors_)[slot_type::index] = duplicate ? parse_slot_state::duplicate : parse_slot_state::invalid_type;
        }
        slot.mark_present_without_value();
        return true;
    }

    [[nodiscard]] bool bind(std::string_view key, std::string_view field_value, form_value_encoding encoding) {
        bool result = true;
        const bool matched = visit_model_field_by_wire_name(value_, model_access::schema<model_type>(), key, result, [&](auto& slot) {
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
                if (state == parse_slot_state::duplicate || state == parse_slot_state::invalid_type) {
                    const model_path root;
                    const model_path path(root, slot.wire_name());
                    if (state == parse_slot_state::duplicate) {
                        issues_.push_back(path.make_issue("duplicate", "is duplicated"));
                    } else {
                        issues_.push_back(path.make_issue("invalid_type", expected_type_name<typename slot_type::value_type, slot_type::binary_encoding>()));
                    }
                }
            });
        }
        if constexpr (model_access::has_default<model_type>()) {
            if (issues_.empty() && model_validation_access::structure_valid(value_)) {
                visit_model_fields(value_, [](const auto&, auto& slot) {
                    slot.apply_default();
                });
            }
        }
        return finish_model_parse(std::move(value_), std::move(issues_));
    }

    form_parse_budget budget_;
    model_type value_ = model_access::empty<model_type>();
    std::optional<std::array<parse_slot_state, model_access::field_count<model_type>()>> scalar_errors_;
    std::vector<validation_issue> issues_;
};

}  // namespace ruvia::detail

namespace ruvia::detail {

template <typename t_type>
inline constexpr bool is_form_output_scalar = is_model_text<t_type> || is_model_scalar<t_type> || is_ruvia_bytes<t_type> || is_ruvia_enum<t_type> || is_ruvia_uuid<t_type> || is_ruvia_decimal<t_type> || is_chrono_timestamp<t_type> || is_civil_date<t_type>;

template <typename t_type>
inline constexpr bool is_form_output_field = is_form_output_scalar<t_type> || (is_model_sequence<t_type> && [] {
    if constexpr (is_model_sequence<t_type>) {
        return is_form_output_scalar<typename std::remove_cvref_t<t_type>::value_type>;
    }
    return false;
}());

template <typename... descriptor_types>
[[nodiscard]] consteval bool all_schema_fields_form_serializable(model_schema<descriptor_types...>) noexcept {
    return (is_form_output_field<typename descriptor_types::value_type> && ...);
}

template <typename model_type>
concept is_form_serializable_model = ruvia_model<model_type> && all_schema_fields_form_serializable(model_access::schema<std::remove_cvref_t<model_type>>());

inline void append_url_encoded_form_pair(std::string& out, std::string_view key, std::string_view value, std::string& scratch) {
    if (!out.empty()) {
        out.push_back('&');
    }
    out.append(percent_encode_url_component(key, scratch, {.space_as_plus_ = true}));
    out.push_back('=');
    out.append(percent_encode_url_component(value, scratch, {.space_as_plus_ = true}));
}

template <typename field_type, bytes_encoding bin_encoding>
void append_form_scalar_pair(std::string& out, std::string_view key, const field_type& value, std::string& encode_scratch, std::string& value_scratch) {
    if constexpr (is_model_text<field_type>) {
        append_url_encoded_form_pair(out, key, value.view(), encode_scratch);
    } else if constexpr (std::same_as<field_type, bool>) {
        append_url_encoded_form_pair(out, key, value ? std::string_view("true") : std::string_view("false"), encode_scratch);
    } else if constexpr (is_model_integer<field_type>) {
        std::array<char, max_decimal_size> buffer{};
        append_url_encoded_form_pair(out, key, format_decimal(buffer, value), encode_scratch);
    } else if constexpr (is_model_floating<field_type>) {
        if (!std::isfinite(value)) {
            throw std::invalid_argument("form floating-point field must be finite");
        }
        std::array<char, 64> buffer{};
        const auto [end, ec] = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        if (ec != std::errc{}) {
            throw std::runtime_error("failed to format floating-point form field");
        }
        append_url_encoded_form_pair(out, key, std::string_view(buffer.data(), static_cast<std::size_t>(end - buffer.data())), encode_scratch);
    } else if constexpr (is_ruvia_bytes<field_type>) {
        value_scratch.clear();
        append_model_binary(value_scratch, value.view(), bin_encoding);
        append_url_encoded_form_pair(out, key, value_scratch, encode_scratch);
    } else if constexpr (is_ruvia_enum<field_type>) {
        append_url_encoded_form_pair(out, key, require_enum_name(value), encode_scratch);
    } else if constexpr (is_ruvia_uuid<field_type>) {
        std::array<char, uuid::text_size> buffer{};
        append_url_encoded_form_pair(out, key, value.format_to(buffer), encode_scratch);
    } else if constexpr (is_ruvia_decimal<field_type>) {
        std::array<char, decimal::max_text_size> buffer{};
        append_url_encoded_form_pair(out, key, value.format_to(buffer), encode_scratch);
    } else if constexpr (is_chrono_timestamp<field_type>) {
        std::array<char, rfc3339_utc_max_size> buffer{};
        append_url_encoded_form_pair(out, key, format_model_timestamp(value, buffer), encode_scratch);
    } else if constexpr (is_civil_date<field_type>) {
        std::array<char, civil_date_wire_size> buffer{};
        format_model_civil_date(value, buffer);
        append_url_encoded_form_pair(out, key, std::string_view(buffer.data(), buffer.size()), encode_scratch);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

template <ruvia_model t_type>
    requires detail::is_form_serializable_model<t_type>
inline void append_form(std::string& output, const t_type& value) {
    std::string encode_scratch;
    std::string value_scratch;
    visit_model_fields(value, [&](const auto&, const auto& slot) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        using field_type = typename slot_type::value_type;
        const auto& field_value = slot.value();
        if constexpr (slot_type::required) {
            if (!field_value && !(slot_type::nullable && slot.is_null())) {
                throw std::logic_error("cannot serialize unset required model field");
            }
        }
        if (!field_value || (slot.omit_empty() && detail::is_empty_value(*field_value))) {
            return;
        }
        if constexpr (detail::is_model_sequence<field_type>) {
            using elem_type = typename field_type::value_type;
            for (const auto& elem : *field_value) {
                detail::append_form_scalar_pair<elem_type, slot_type::binary_encoding>(output, slot.wire_name(), elem, encode_scratch, value_scratch);
            }
        } else {
            detail::append_form_scalar_pair<field_type, slot_type::binary_encoding>(output, slot.wire_name(), *field_value, encode_scratch, value_scratch);
        }
    });
}

template <ruvia_model t_type>
    requires detail::is_form_serializable_model<t_type>
[[nodiscard]] inline std::string to_form(const t_type& value) {
    std::string out;
    append_form(out, value);
    return out;
}

template <typename t_type>
    requires detail::is_form_serializable_model<t_type>
struct form_model_codec<t_type> final {
    [[nodiscard]] static std::string serialize(const t_type& value) {
        return to_form(value);
    }
};

template <ruvia_model t_type>
    requires detail::is_form_parsable_model<t_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_form(std::string_view body, model_parse_options options = {}) {
    detail::validate_model_parse_options(options);
    return detail::form_model_parser<t_type>::parse(body, options);
}

}  // namespace ruvia
