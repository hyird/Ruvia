#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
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
#include "ruvia/model_scalars.h"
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

template <typename model_type>
concept is_form_parsable_model = ruvia_model<model_type> && model_input_field<model_type> &&
    !contains_model_property<model_property::json_only, std::remove_cvref_t<model_type>>;

struct form_decode_buffer final {
    std::array<char, 128> bytes_;
    std::string overflow_;
};

class form_parse_budget final : public model_parse_budget {
public:
    explicit form_parse_budget(const form_parse_options& options) noexcept :
        model_parse_budget(options.limits_) {}

    // Only transformed components need scratch. The result borrows the buffer
    // until its next decode; literal components keep borrowing the request.
    [[nodiscard]] std::optional<std::string_view> decode(std::string_view input, form_decode_buffer& buffer);
};

class form_bracket_path final {
public:
    [[nodiscard]] std::span<const std::string_view> split(std::string_view key) noexcept;

private:
    std::array<std::string_view, max_json_depth> segments_;
};

// The schema, not the spelling of the first key, selects a map, array or
// model. Model children are addressed by slot, so aliases coalesce here.
struct form_bracket_node final {
    using scalar_list = std::vector<std::string_view>;
    using object_entries = model_map<form_bracket_node>;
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

    [[nodiscard]] bool append(std::string_view raw, form_parse_budget& budget);
    [[nodiscard]] form_bracket_node* member_for(std::string_view key, form_parse_budget& budget, bool charge_element = true);
    [[nodiscard]] bool stage_unknown(std::size_t field_count, std::span<const std::string_view> parts, form_parse_budget& budget);
    [[nodiscard]] std::pair<form_bracket_node*, std::size_t> element_for(std::string_view key, form_parse_budget& budget);
    [[nodiscard]] form_bracket_node* indexed_child(std::size_t index, form_parse_budget& budget, bool charge_elements);
};

enum class form_value_encoding : std::uint8_t {
    url_encoded,
    decoded,
};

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
    // Public parsers and request readers validate options at the boundary.
    template <bool fold_case = false, typename input_type>
    [[nodiscard]] static tl::expected<model_type, model_parse_error> parse(input_type input, form_parse_options options) {
        constexpr bool encoded = std::same_as<input_type, std::string_view>;
        form_model_parser parser(options, encoded ? form_value_encoding::url_encoded : form_value_encoding::decoded);
        if (parser.budget_.consume_bytes(sizeof(model_type)) && parser.read<fold_case>(input, options.bracket_notation_) && !parser.budget_.exhausted()) {
            return finish_model_parse(std::move(parser.value_), std::move(parser.issues_));
        }
        const bool exhausted = parser.budget_.exhausted();
        const std::string_view message = encoded
            ? (exhausted ? std::string_view("form body quota exceeded") : std::string_view("invalid form body"))
            : (exhausted ? std::string_view("request field quota exceeded") : std::string_view("invalid request fields"));
        return tl::unexpected(model_parse_error(model_parse_error::code_type::invalid_format, message));
    }

private:
    form_model_parser(const form_parse_options& options, form_value_encoding encoding) :
        budget_(options),
        encoding_(encoding) {}

    template <typename visitor_type>
    [[nodiscard]] bool read_pairs(std::string_view body, const visitor_type& visit) {
        form_decode_buffer names;
        return visit_url_encoded_pairs(body, [&](std::string_view name, std::string_view raw) {
            if (!budget_.consume_scanned_token()) {
                return false;
            }
            const auto key = budget_.decode(name, names);
            return key && budget_.can_afford_bytes(key->size()) && visit(*key, raw);
        });
    }

    template <typename visitor_type>
    [[nodiscard]] bool read_pairs(std::span<const http_header_view> fields, const visitor_type& visit) {
        for (const auto& field : fields) {
            if (!budget_.consume_scanned_token() || !visit(field.name(), field.value())) {
                return false;
            }
        }
        return true;
    }

    template <bool fold_case, typename input_type>
    [[nodiscard]] bool read(input_type input, bool brackets) {
        const model_path root;
        if (brackets) {
            form_bracket_node tree;
            form_bracket_path path;
            if (!read_pairs(input, [&](std::string_view key, std::string_view raw) {
                const auto parts = path.split(key);
                return !parts.empty() && stage<model_type, fold_case>(tree, parts, raw, root);
            })) {
                return false;
            }
            bind_bracket_model(tree, value_, root);
            return true;
        }

        model_field_errors<model_type> errors;
        if (!read_pairs(input, [&](std::string_view key, std::string_view raw) {
            return visit_model_field_by_wire_name<fold_case>(value_, key, [&](auto& slot) {
                return bind_flat(slot, raw, errors);
            }, [&] {
                return record_unknown(root, key);
            });
        })) {
            return false;
        }
        errors.report(value_, root, [this](const model_path& path, std::string_view code, std::string_view message) {
            issues_.push_back(path.make_issue(code, message));
        });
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
        issues_.push_back(model_path(prefix, key).make_issue("unknown_field", "is not declared"));
        return true;
    }

    template <typename value_type, bool fold_case = false>
    [[nodiscard]] bool stage(form_bracket_node& node, std::span<const std::string_view> parts, std::string_view raw, const model_path& path) {
        if (parts.empty()) {
            return node.append(raw, budget_);
        }
        const auto key = parts.front();
        const auto tail = parts.subspan(1);
        if constexpr (is_model<value_type>) {
            return visit_model_slot_index<value_type, fold_case>(key, [&]<std::size_t index> {
                using field = decltype(model_access::slot<index>(std::declval<value_type&>()));
                auto* child = node.indexed_child(index, budget_, false);
                return child && stage<typename field::value_type>(*child, tail, raw, model_path(path, field::wire_name()));
            }, [&] {
                return node.stage_unknown(model_access::field_count<value_type>(), parts, budget_) && record_unknown(path, key);
            });
        } else if constexpr (is_ruvia_map<value_type>) {
            auto* child = node.member_for(key, budget_);
            return child && stage<typename value_type::mapped_type>(*child, tail, raw, model_path(path, key));
        } else if constexpr (is_model_sequence<value_type>) {
            const auto [child, index] = node.element_for(key, budget_);
            return child && stage<typename value_type::value_type>(*child, tail, raw, model_path(path, index));
        } else {
            return false;
        }
    }

    template <typename nested_type>
    void bind_bracket_model(const form_bracket_node& node, nested_type& value, const model_path& prefix) {
        const auto* fields = node.as_array();
        if (!fields) {
            return;
        }
        visit_model_fields(value, [&](const auto&, auto& slot) {
            using field = std::remove_cvref_t<decltype(slot)>;
            if (field::index >= fields->size() || !(*fields)[field::index] || budget_.exhausted()) {
                return;
            }
            const model_path path(prefix, slot.wire_name());
            auto parsed = parse_bracket_value<typename field::value_type, field::binary_encoding>(*(*fields)[field::index], path);
            if (parsed) {
                slot.emplace_parsed(std::move(*parsed));
            } else {
                slot.mark_present_without_value();
            }
        });
    }

    template <typename value_type, bytes_encoding encoding>
    [[nodiscard]] std::optional<value_type> parse_scalar(std::string_view raw, const model_path& path) {
        auto parsed = parse_form_value<value_type, encoding>(raw, encoding_, budget_);
        if (!parsed && !budget_.exhausted()) {
            issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, encoding>()));
        }
        return parsed;
    }

    template <typename value_type, bytes_encoding encoding>
    [[nodiscard]] std::optional<value_type> parse_bracket_value(const form_bracket_node& node, const model_path& path) {
        if constexpr (is_form_scalar_or_text<value_type>) {
            const auto& scalars = *node.as_scalars();
            if (scalars.size() > 1) {
                issues_.push_back(path.make_issue("duplicate", "is duplicated"));
                return std::nullopt;
            }
            return parse_scalar<value_type, encoding>(scalars.front(), path);
        } else if constexpr (is_model_sequence<value_type>) {
            using element = typename value_type::value_type;
            value_type result;
            if (const auto* items = node.as_array()) {
                // Explicit indices (including holes) were charged while staging.
                for (std::size_t index = 0; index < items->size(); ++index) {
                    const auto& item = (*items)[index];
                    if (!item) {
                        continue;
                    }
                    if (!budget_.consume_bytes(model_collection_item_bytes<value_type>)) {
                        return std::nullopt;
                    }
                    auto parsed = parse_bracket_value<element, encoding>(*item, model_path(path, index));
                    if (!parsed) {
                        return std::nullopt;
                    }
                    model_value_factory::emplace_parsed(result, std::move(*parsed));
                }
                return result;
            }
            if constexpr (is_form_scalar_or_text<element>) {
                for (const auto raw : *node.as_scalars()) {
                    if (!budget_.consume_element() || !budget_.consume_bytes(model_collection_item_bytes<value_type>)) {
                        return std::nullopt;
                    }
                    auto parsed = parse_scalar<element, encoding>(raw, model_path(path, result.size()));
                    if (!parsed) {
                        return std::nullopt;
                    }
                    model_value_factory::emplace_parsed(result, std::move(*parsed));
                }
                return result;
            }
        } else if constexpr (is_ruvia_map<value_type>) {
            if (const auto* entries = node.as_object()) {
                value_type result;
                for (const auto& entry : *entries) {
                    if (!budget_.consume_bytes(model_collection_item_bytes<value_type>) || !budget_.consume_bytes(entry.key_.size())) {
                        return std::nullopt;
                    }
                    const auto key = entry.key_.view();
                    auto parsed = parse_bracket_value<typename value_type::mapped_type, encoding>(entry.value_, model_path(path, key));
                    if (!parsed) {
                        return std::nullopt;
                    }
                    model_value_factory::emplace_parsed_map_new(result, key, std::move(*parsed), model_value_factory::prepare_map_key(result, key));
                }
                return result;
            }
        } else if constexpr (is_model<value_type>) {
            if (!node.as_scalars()) {
                if (!budget_.consume_bytes(sizeof(value_type))) {
                    return std::nullopt;
                }
                auto result = model_access::empty<value_type>();
                bind_bracket_model(node, result, path);
                return result;
            }
        }
        issues_.push_back(path.make_issue("invalid_type", expected_type_name<value_type, encoding>()));
        return std::nullopt;
    }

    template <typename slot_type>
    [[nodiscard]] bool bind_flat(slot_type& slot, std::string_view raw, model_field_errors<model_type>& errors) {
        using value_type = typename slot_type::value_type;
        if constexpr (is_ruvia_array<value_type> && is_form_field<value_type>) {
            if (!budget_.consume_element() || !budget_.consume_bytes(model_collection_item_bytes<value_type>)) {
                return false;
            }
            if (slot.is_present() && !slot.has_value()) {
                return true;
            }
            const model_path root;
            const model_path field_path(root, slot.wire_name());
            const model_path path(field_path, slot.has_value() ? slot.value()->size() : 0);
            auto item = parse_scalar<typename value_type::value_type, slot_type::binary_encoding>(raw, path);
            if (item) {
                model_value_factory::emplace_parsed(slot.ensure(), std::move(*item));
            } else {
                slot.mark_present_without_value();
            }
        } else {
            if constexpr (is_form_scalar_or_text<value_type>) {
                if (!slot.is_present()) {
                    auto item = parse_form_value<value_type, slot_type::binary_encoding>(raw, encoding_, budget_);
                    if (item) {
                        slot.emplace_parsed(std::move(*item));
                        return true;
                    }
                }
            }
            errors.reject(slot);
        }
        return !budget_.exhausted();
    }

    form_parse_budget budget_;
    form_value_encoding encoding_;
    model_type value_ = model_access::empty<model_type>();
    std::vector<validation_issue> issues_;
};

}  // namespace ruvia::detail

namespace ruvia::detail {

template <typename t_type>
inline constexpr bool is_form_output_scalar = is_form_scalar_or_text<t_type> || std::same_as<t_type, model_string_view>;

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

void append_url_encoded_form_pair(std::string& out, std::string_view key, std::string_view value, std::string& scratch);

template <typename field_type, bytes_encoding bin_encoding>
void append_form_scalar_pair(std::string& out, std::string_view key, const field_type& value, std::string& encode_scratch, std::string& value_scratch) {
    if constexpr (is_model_text<field_type>) {
        append_url_encoded_form_pair(out, key, std::string_view(value), encode_scratch);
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
        append_encoded_binary(value_scratch, byte_view(value), bin_encoding);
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
    detail::visit_serialized_fields(value, [&](const auto& slot, const auto* field_value) {
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        using field_type = typename slot_type::value_type;
        if (!field_value) {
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
[[nodiscard]] tl::expected<t_type, model_parse_error> parse_form(std::string_view body, form_parse_options options = {}) {
    detail::validate_model_parse_limits(options.limits_);
    return detail::form_model_parser<t_type>::parse(body, options);
}

}  // namespace ruvia
