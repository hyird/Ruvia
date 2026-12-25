#pragma once

#include <cstddef>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>

#include "ruvia/entity_storage.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_scalars.h"
#include "ruvia/model_schema.h"

namespace ruvia {

template <typename t_type>
concept any_entity = std::same_as<t_type, std::remove_cvref_t<t_type>> &&
    requires { typename t_type::columns_type; } &&
    ((requires { requires std::same_as<t_type, typename t_type::db_entity_type>; }) ||
        (requires { requires std::same_as<t_type, typename t_type::db_projection_type>; }) ||
        (requires { requires std::same_as<t_type, typename t_type::redis_entity_type>; }));

template <typename t_type>
concept writable_entity = any_entity<t_type> && !requires { typename t_type::db_projection_type; };

namespace detail {

template <typename column_type>
consteval bool is_raw_json_entity_column() noexcept {
    if constexpr (requires { column_type::data_type; }) {
        using data_enum = std::remove_cvref_t<decltype(column_type::data_type)>;
        if constexpr (requires { data_enum::json; data_enum::jsonb; }) {
            return column_type::data_type == data_enum::json || column_type::data_type == data_enum::jsonb;
        }
    }
    return false;
}

template <typename column_type>
consteval bool is_patchable_entity_column() noexcept {
    if constexpr (requires { column_type::options.read_only_; column_type::options.generated_type_; }) {
        using generated_enum = std::remove_cvref_t<decltype(column_type::options.generated_type_)>;
        return !column_type::options.read_only_ && column_type::options.generated_type_ == generated_enum::none;
    }
    return true;
}

void append_raw_entity_json(std::string& output, std::string_view raw);

template <typename value_type>
void append_entity_json_scalar_or_array(std::string& output, const value_type& value, bytes_encoding binary_encoding) {
    if constexpr (std::is_same_v<value_type, std::string>) {
        append_json_string(output, value);
    } else if constexpr (std::is_same_v<value_type, model_bytes>) {
        append_model_binary(output, value.view(), binary_encoding);
    } else if constexpr (is_ruvia_json_value<value_type> || is_ruvia_json_object<value_type>) {
        output.append(value.view());
    } else if constexpr (is_optional<value_type>::value) {
        if (!value) {
            output.append("null");
        } else {
            append_entity_json_scalar_or_array(output, *value, binary_encoding);
        }
    } else if constexpr (is_std_vector<value_type>::value) {
        output.push_back('[');
        bool first = true;
        for (const auto& item : value) {
            if (!first) {
                output.push_back(',');
            }
            first = false;
            if constexpr (std::is_same_v<typename is_std_vector<value_type>::value_type, bool>) {
                append_json_scalar(output, static_cast<bool>(item));
            } else {
                append_entity_json_scalar_or_array(output, item, binary_encoding);
            }
        }
        output.push_back(']');
    } else {
        append_json_scalar(output, value);
    }
}

}  // namespace detail

template <any_entity entity_type>
void append_json(std::string& output, const entity_type& entity, bytes_encoding binary_encoding = bytes_encoding::base64);

template <any_entity entity_type>
void append_json(std::string& output, const entity_rows<entity_type>& rows, bytes_encoding binary_encoding = bytes_encoding::base64) {
    output.push_back('[');
    bool first = true;
    for (const auto& row : rows) {
        if (!first) {
            output.push_back(',');
        }
        first = false;
        append_json(output, row, binary_encoding);
    }
    output.push_back(']');
}

template <any_entity entity_type>
void append_json(std::string& output, const entity_type& entity, bytes_encoding binary_encoding) {
    output.push_back('{');
    bool first = true;
    detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t> {
        if (!entity.template is_set<column_type::name>()) {
            return;
        }
        if (!first) {
            output.push_back(',');
        }
        first = false;
        append_json_string(output, column_type::name.view());
        output.push_back(':');
        if (entity.template is_null<column_type::name>()) {
            output.append("null");
            return;
        }
        const auto& value = entity.template get<column_type::name>();
        if constexpr (detail::is_raw_json_entity_column<column_type>() && (std::is_same_v<typename column_type::value_type, std::string> || std::is_same_v<typename column_type::value_type, model_string>)) {
            detail::append_raw_entity_json(output, std::string_view(value));
        } else {
            detail::append_entity_json_scalar_or_array(output, value, binary_encoding);
        }
    });
    if constexpr (requires { typename entity_type::relations_type; }) {
        detail::for_each_descriptor<typename entity_type::relations_type>([&]<typename relation_type, std::size_t> {
            if (!entity.template is_set<relation_type::name>()) {
                return;
            }
            if (!first) {
                output.push_back(',');
            }
            first = false;
            append_json_string(output, relation_type::name.view());
            output.push_back(':');
            if (entity.template is_null<relation_type::name>()) {
                output.append("null");
                return;
            }
            append_json(output, entity.template get<relation_type::name>(), binary_encoding);
        });
    }
    output.push_back('}');
}

template <any_entity entity_type>
[[nodiscard]] std::string to_json(const entity_type& entity, bytes_encoding binary_encoding = bytes_encoding::base64) {
    std::string output;
    append_json(output, entity, binary_encoding);
    return output;
}

template <any_entity entity_type>
[[nodiscard]] std::string to_json(const entity_rows<entity_type>& rows, bytes_encoding binary_encoding = bytes_encoding::base64) {
    std::string output;
    append_json(output, rows, binary_encoding);
    return output;
}

template <ruvia_model model_type, any_entity entity_type>
    requires model_input_field<model_type>
[[nodiscard]] model_type from_entity(const entity_type& source);

namespace detail {

template <typename target_type, typename source_type>
void assign_patch_value(target_type& out, const source_type& value) {
    if constexpr (is_std_vector<target_type>::value && is_ruvia_array<source_type>) {
        using element_type = typename is_std_vector<target_type>::value_type;
        target_type converted;
        converted.reserve(value.size());
        for (const typename source_type::value_type& item : value) {
            auto elem = entity_value_slot<element_type>::make_value();
            assign_patch_value(elem, item);
            converted.push_back(std::move(elem));
        }
        commit_entity_value(out, std::move(converted));
    } else if constexpr (std::is_same_v<target_type, std::string> && (is_ruvia_json_value<source_type> || is_ruvia_json_object<source_type>)) {
        std::string owned(value.view());
        commit_entity_value(out, std::move(owned));
    } else if constexpr (std::is_same_v<target_type, model_string> && (is_ruvia_json_value<source_type> || is_ruvia_json_object<source_type>)) {
        commit_entity_value(out, model_string(value.view()));
    } else {
        assign_entity_value(out, value);
    }
}

template <typename field_type, typename source_type>
[[nodiscard]] field_type convert_entity_to_model_value(const source_type& value) {
    if constexpr (is_model<field_type> && any_entity<source_type>) {
        return ::ruvia::from_entity<field_type>(value);
    } else if constexpr (is_ruvia_array<field_type>) {
        using element_type = typename field_type::value_type;
        field_type result;
        result.reserve(value.size());
        for (const auto& item : value) {
            if constexpr (std::is_same_v<source_type, std::vector<bool>>) {
                result.push_back(convert_entity_to_model_value<element_type>(static_cast<bool>(item)));
            } else {
                result.push_back(convert_entity_to_model_value<element_type>(item));
            }
        }
        return result;
    } else if constexpr (std::is_same_v<field_type, json_value> && (std::is_same_v<source_type, std::string> || std::is_same_v<source_type, model_string>)) {
        auto parsed = json_value::parse(std::string(std::string_view(value)));
        if (!parsed.has_value()) {
            throw conversion_error(conversion_error::code_type::invalid_format, "entity JSON field is not valid JSON");
        }
        return std::move(*parsed);
    } else if constexpr (std::is_same_v<field_type, json_object> && (std::is_same_v<source_type, std::string> || std::is_same_v<source_type, model_string>)) {
        auto parsed = json_object::parse(std::string(std::string_view(value)));
        if (!parsed.has_value()) {
            throw conversion_error(conversion_error::code_type::invalid_format, "entity JSON field is not a valid JSON object");
        }
        return std::move(*parsed);
    } else if constexpr (std::is_same_v<field_type, model_string>) {
        return model_string(std::string_view(value));
    } else if constexpr (std::is_same_v<field_type, model_bytes>) {
        return value.clone();
    } else if constexpr (is_model_integer<field_type> && is_model_integer<source_type>) {
        if (!std::in_range<field_type>(value)) {
            throw conversion_error(conversion_error::code_type::out_of_range, "entity integer value is out of range for model field");
        }
        return static_cast<field_type>(value);
    } else if constexpr (is_model_floating<field_type> && (is_model_integer<source_type> || std::is_floating_point_v<source_type>)) {
        if constexpr (std::is_floating_point_v<source_type>) {
            return checked_model_float<field_type>(value);
        } else {
            return static_cast<field_type>(value);
        }
    } else if constexpr (is_chrono_timestamp<field_type> && is_chrono_timestamp<source_type>) {
        if (!timestamp_fits<field_type>(value)) {
            throw conversion_error(conversion_error::code_type::out_of_range, "entity timestamp value is out of range for model field");
        }
        return field_type(value);
    } else {
        return field_type(value);
    }
}

}  // namespace detail

// Two-phase transactional patch from an input RUVIA_MODEL (satisfying model_input_field,
// i.e. without output-only model_string_view fields) onto an entity:
// - Missing model fields leave the entity column untouched.
// - Explicit `null` model fields call `set_null()` (or throw std::invalid_argument if non-nullable).
// - Present values convert and assign onto matching writable entity columns.
// On any exception, `target` remains completely unchanged.
template <writable_entity entity_type, ruvia_model model_type>
    requires model_input_field<model_type>
void apply_model_patch(entity_type& target, const model_type& patch) {
    using columns_type = typename entity_type::columns_type;
    using staged_storage_type = typename detail::entity_storage_from_tuple<columns_type>::type;
    staged_storage_type staged{};
    visit_model_fields(patch, [&](const auto& descriptor, const auto& slot) {
        using descriptor_type = std::remove_cvref_t<decltype(descriptor)>;
        constexpr auto field_name = descriptor_type::source_name;
        constexpr auto col_index = detail::descriptor_index<columns_type, field_name>();
        if constexpr (col_index < std::tuple_size_v<columns_type>) {
            using column_type = std::tuple_element_t<col_index, columns_type>;
            if constexpr (detail::is_patchable_entity_column<column_type>()) {
                if (!slot.is_present()) {
                    return;
                }
                if (slot.is_null()) {
                    if constexpr (column_type::options.nullable_) {
                        staged.template set_null<field_name>();
                    } else {
                        throw std::invalid_argument("cannot patch non-nullable entity column with null");
                    }
                    return;
                }
                if (slot.has_value()) {
                    auto converted = detail::entity_value_slot<typename column_type::value_type>::make_value();
                    detail::assign_patch_value(converted, *slot.value());
                    staged.template set<field_name>(std::move(converted));
                }
            }
        }
    });
    detail::for_each_descriptor<columns_type>([&]<typename column_type, std::size_t> {
        if constexpr (detail::is_patchable_entity_column<column_type>()) {
            if (!staged.template is_set<column_type::name>()) {
                return;
            }
            if (staged.template is_null<column_type::name>()) {
                if constexpr (column_type::options.nullable_) {
                    target.template set_null<column_type::name>();
                }
                return;
            }
            target.template set<column_type::name>(std::move(staged).template take<column_type::name>());
        }
    });
}

// Maps set columns (and loaded relations on db_entity) of `source` into a RUVIA_MODEL.
// Unset columns/unloaded relations leave the corresponding model fields unset.
template <ruvia_model model_type, any_entity entity_type>
    requires model_input_field<model_type>
[[nodiscard]] model_type from_entity(const entity_type& source) {
    model_type result{};
    visit_model_fields(result, [&](const auto& descriptor, auto& slot) {
        using descriptor_type = std::remove_cvref_t<decltype(descriptor)>;
        using slot_type = std::remove_cvref_t<decltype(slot)>;
        using field_value_type = typename slot_type::value_type;
        constexpr auto field_name = descriptor_type::source_name;
        constexpr auto col_index = detail::descriptor_index<typename entity_type::columns_type, field_name>();
        if constexpr (col_index < std::tuple_size_v<typename entity_type::columns_type>) {
            if (!source.template is_set<field_name>()) {
                return;
            }
            if (source.template is_null<field_name>()) {
                if constexpr (slot_type::nullable) {
                    slot.assign(nullptr);
                } else {
                    throw conversion_error(conversion_error::code_type::unexpected_null, "NULL entity column cannot map to non-nullable model field");
                }
                return;
            }
            slot.assign(detail::convert_entity_to_model_value<field_value_type>(source.template get<field_name>()));
        } else if constexpr (requires { typename entity_type::relations_type; }) {
            constexpr auto rel_index = detail::descriptor_index<typename entity_type::relations_type, field_name>();
            if constexpr (rel_index < std::tuple_size_v<typename entity_type::relations_type>) {
                if (!source.template is_set<field_name>()) {
                    return;
                }
                if (source.template is_null<field_name>()) {
                    if constexpr (slot_type::nullable) {
                        slot.assign(nullptr);
                    } else {
                        throw conversion_error(conversion_error::code_type::unexpected_null, "NULL entity relation cannot map to non-nullable model field");
                    }
                    return;
                }
                slot.assign(detail::convert_entity_to_model_value<field_value_type>(source.template get<field_name>()));
            }
        }
    });
    return result;
}

}  // namespace ruvia
