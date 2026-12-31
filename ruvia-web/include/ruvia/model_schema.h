#pragma once

#include <array>
#include <bitset>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/borrowed_text.h"
#include "ruvia/fixed_string.h"
#include "ruvia/model_rules.h"
#include "ruvia/model_scalars.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia {

enum class naming_convention : std::uint8_t {
    identity,
    camel_case,
};

namespace detail {

template <fixed_string input>
[[nodiscard]] consteval std::size_t camel_case_length() noexcept {
    const auto text = input.view();
    std::size_t length = 0;
    bool capitalize_next = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '_' && length != 0 && i + 1 < text.size() && text[i + 1] != '_') {
            capitalize_next = true;
            continue;
        }
        (void)capitalize_next;
        capitalize_next = false;
        ++length;
    }
    return length;
}

template <fixed_string input, naming_convention convention>
[[nodiscard]] consteval auto apply_naming_convention() noexcept {
    if constexpr (convention == naming_convention::identity) {
        return input;
    } else {
        constexpr std::size_t out_len = camel_case_length<input>();
        fixed_string<out_len + 1> result{};
        const auto text = input.view();
        std::size_t out = 0;
        bool capitalize_next = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
            char ch = text[i];
            if (ch == '_' && out != 0 && i + 1 < text.size() && text[i + 1] != '_') {
                capitalize_next = true;
                continue;
            }
            if (capitalize_next && ch >= 'a' && ch <= 'z') {
                ch = static_cast<char>(ch - 'a' + 'A');
            }
            capitalize_next = false;
            result.value_[out++] = ch;
        }
        result.value_[out] = '\0';
        return result;
    }
}

}  // namespace detail

// Field options.
template <auto provider>
struct field_default final {
    using ruvia_default_rule_marker_type = void;
    using ruvia_model_option_marker_type = void;

    [[nodiscard]] static constexpr decltype(auto) value() {
        return provider();
    }
};

template <auto provider>
struct field_initial final {
    using ruvia_initial_rule_marker_type = void;
    using ruvia_model_option_marker_type = void;

    [[nodiscard]] static constexpr decltype(auto) value() {
        return provider();
    }
};

struct field_nullable final {
    using ruvia_model_option_marker_type = void;
};

struct field_omit_empty final {
    using ruvia_model_option_marker_type = void;
};

struct field_emit_null final {
    using ruvia_model_option_marker_type = void;
};

struct field_stringify_int64 final {
    using ruvia_model_option_marker_type = void;
};

struct field_decimal_number final {
    using ruvia_model_option_marker_type = void;
};

struct field_primary_key final {
    using ruvia_model_option_marker_type = void;
};

struct field_raw_json final {
    using ruvia_raw_json_option_marker_type = void;
    using ruvia_model_option_marker_type = void;
};

template <bytes_encoding encoding_value>
struct field_bytes_encoding final {
    using ruvia_bytes_codec_marker_type = void;
    using ruvia_model_option_marker_type = void;
    static constexpr bytes_encoding encoding = encoding_value;
};

template <fixed_string... alias_names>
struct field_aliases final {
    static_assert(sizeof...(alias_names) > 0, "field_aliases (RUVIA_ALIAS) requires at least one wire alias");
    using ruvia_alias_option_marker_type = void;
    using ruvia_model_option_marker_type = void;
    static constexpr std::array<std::string_view, sizeof...(alias_names)> names{alias_names.view()...};
};

template <fixed_string wire_name_value>
struct field_wire_name final {
    using ruvia_wire_name_option_marker_type = void;
    using ruvia_model_option_marker_type = void;
    static constexpr auto name = wire_name_value;
};

// Model-level options.
template <naming_convention convention_value>
struct model_naming_option final {
    using ruvia_model_level_naming_marker_type = void;
    using ruvia_model_level_option_marker_type = void;
    static constexpr naming_convention convention = convention_value;
};

template <auto check_fn>
struct model_validate_option final {
    using ruvia_model_level_validate_marker_type = void;
    using ruvia_model_level_option_marker_type = void;

    template <typename model_type, typename sink_type>
    static void invoke(const model_type& model_value, sink_type& sink) {
        check_fn(model_value, sink);
    }
};

}  // namespace ruvia

namespace ruvia::detail {

template <typename t_type>
[[nodiscard]] bool is_empty_value(const t_type& value) noexcept {
    if constexpr (detail::is_model_text<t_type> || detail::model_has_container_size_rule<t_type>()) {
        return value.empty();
    } else {
        return false;
    }
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_default_rule() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_default_rule_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_initial_rule() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_initial_rule_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_bytes_codec_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_bytes_codec_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_alias_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_alias_option_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_wire_name_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_wire_name_option_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_raw_json_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_raw_json_option_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_read_only_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_read_only_option_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_extension_option() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_extension_slot_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_model_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_model_option_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_option() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_option_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_naming() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_naming_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_validate() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_validate_marker_type; };
}

template <typename... descriptor_types>
struct model_schema final {};

struct empty_model_tag final {};

template <naming_convention model_naming, typename... descriptor_types>
class model_storage;

struct model_access final {
    template <typename model_type>
    [[nodiscard]] static constexpr auto schema() noexcept {
        return typename std::remove_cvref_t<model_type>::ruvia_model_schema_type{};
    }

    template <typename model_type>
    [[nodiscard]] static constexpr auto model_validators() noexcept {
        return typename std::remove_cvref_t<model_type>::ruvia_model_validators_type{};
    }

    template <std::size_t index, typename model_type>
    [[nodiscard]] static decltype(auto) slot(model_type& value) noexcept {
        return value.fields_.template slot<index>();
    }

    template <std::size_t index, typename model_type>
    [[nodiscard]] static const auto& direct_value(const model_type& value) {
        const auto field_slot = value.fields_.template slot<index>();
        return field_slot.direct_value();
    }

    template <std::size_t index, typename model_type>
    [[nodiscard]] static decltype(auto) take_direct(model_type&& value) {
        return std::move(value.fields_).template take_direct<index>();
    }

    template <typename model_type, typename visitor_type>
    static constexpr void visit_extensions(model_type& value, visitor_type&& visitor) {
        value.extensions_.visit(std::forward<visitor_type>(visitor));
    }

    template <fixed_string name, typename model_type>
    [[nodiscard]] static decltype(auto) extension(model_type& value) noexcept {
        return value.extensions_.template slot_by_name<name>();
    }

    template <typename... descriptor_types>
    [[nodiscard]] static constexpr std::size_t schema_field_count(model_schema<descriptor_types...>) noexcept {
        return sizeof...(descriptor_types);
    }

    template <typename model_type>
    [[nodiscard]] static constexpr std::size_t field_count() noexcept {
        return schema_field_count(schema<model_type>());
    }

    template <typename... descriptor_types>
    [[nodiscard]] static constexpr bool schema_has_default(model_schema<descriptor_types...>) noexcept {
        return (descriptor_types::options_type::has_default || ... || false);
    }

    template <typename model_type>
    [[nodiscard]] static constexpr bool has_default() noexcept {
        return schema_has_default(schema<model_type>());
    }

    template <typename model_type>
    [[nodiscard]] static model_type empty() noexcept(noexcept(model_type::make_empty())) {
        return model_type::make_empty();
    }
};

template <typename model_type, typename... descriptor_types, typename visitor_type, std::size_t... indices>
constexpr void visit_model_fields_impl(model_type& model, model_schema<descriptor_types...>, visitor_type& visitor, std::index_sequence<indices...>) {
    (([&] {
        auto slot = model_access::slot<indices>(model);
        visitor(descriptor_types{}, slot);
    }()),
        ...);
}

template <typename model_type, typename... descriptor_types, typename visitor_type>
constexpr void visit_model_fields_impl(model_type& model, model_schema<descriptor_types...> schema, visitor_type& visitor) {
    visit_model_fields_impl(model, schema, visitor, std::index_sequence_for<descriptor_types...>{});
}

template <typename model_type, typename... validator_option_types>
void run_model_level_validators(const model_type& model_value, const model_path& prefix, ::ruvia::model_issue_sink& sink, std::tuple<validator_option_types...>) {
    if constexpr (sizeof...(validator_option_types) > 0) {
        auto scoped = model_issue_sink_access::scoped(sink, prefix);
        (validator_option_types::invoke(model_value, scoped), ...);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

// Visits every declared field in declaration order as `visitor(descriptor, slot)`. `descriptor` is the
// field's required_field / optional_field type; `slot` is the field storage, const for a const model.
template <ruvia_model model_type, typename visitor_type>
constexpr void visit_model_fields(model_type& model, visitor_type&& visitor) {
    detail::visit_model_fields_impl(model, detail::model_access::schema<model_type>(), visitor);
}

}  // namespace ruvia

namespace ruvia::detail {

// Stop schema inspection at a back edge; sibling fields still participate.
template <model_property kind, typename model_type, typename... ancestors>
    requires is_model<model_type>
inline constexpr bool contains_model_property<kind, model_type, ancestors...> = [] {
    if constexpr ((std::same_as<model_type, ancestors> || ...)) {
        return false;
    } else {
        return []<typename... fields>(model_schema<fields...>) {
            return (contains_model_property<kind, std::remove_cvref_t<typename fields::value_type>, ancestors..., model_type> || ...);
        }(typename model_type::ruvia_model_schema_type{});
    }
}();

struct model_validation_access final {
    static void prepend_issues(validator& out, std::vector<validation_issue>&& earlier) {
        out.prepend_issues(std::move(earlier));
    }

    template <typename model_type>
    [[nodiscard]] static bool structure_valid(const model_type& model) {
        return structure_valid_impl<false>(model);
    }

    template <typename model_type>
    static void validate_model(const model_type& model_value, validator& validator_value) {
        model_issue_sink sink(validator_value);
        const model_path root;
        (void)validate_structure(model_value, root, sink);
        validate_field_rules(model_value, root, sink, true);
    }

    template <typename value_type>
    [[nodiscard]] static consteval bool contains_model() noexcept {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type> || is_tagged_variant<t_type>) {
            return true;
        } else if constexpr (is_model_sequence<t_type> || is_ruvia_map<t_type>) {
            return contains_model<typename ruvia_container_element_type<t_type>::type>();
        } else {
            return false;
        }
    }

    template <typename t_type>
    struct ruvia_container_element_type final {
        using type = typename t_type::value_type;
    };
    template <typename t_type>
        requires is_ruvia_map<t_type>
    struct ruvia_container_element_type<t_type> final {
        using type = typename t_type::mapped_type;
    };

    template <typename... descriptor_types>
    [[nodiscard]] static consteval bool schema_has_non_recursive_rules(model_schema<descriptor_types...>) noexcept {
        return ((descriptor_types::has_field_rules || has_non_recursive_rules<typename descriptor_types::value_type>()) || ... || false);
    }

    template <typename... alt_types>
    [[nodiscard]] static consteval bool list_has_non_recursive_rules(type_list<alt_types...>) noexcept {
        return (has_non_recursive_rules<alt_types>() || ... || false);
    }

    template <typename value_type>
    [[nodiscard]] static consteval bool has_non_recursive_rules() noexcept {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_ruvia_boxed_array<t_type> || is_model_span<t_type>) {
            return contains_model<typename t_type::value_type>();
        } else if constexpr (is_model<t_type>) {
            return std::tuple_size_v<typename t_type::ruvia_model_validators_type> > 0 || schema_has_non_recursive_rules(typename t_type::ruvia_model_schema_type{});
        } else if constexpr (is_tagged_variant<t_type>) {
            return list_has_non_recursive_rules(typename tagged_variant_traits<t_type>::alternatives_type{});
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_map<t_type>) {
            return has_non_recursive_rules<typename ruvia_container_element_type<t_type>::type>();
        } else {
            return false;
        }
    }

    template <typename value_type>
    [[nodiscard]] static bool validate_value(const value_type& value, validator& validator_value, bool allow_model_validators = true) {
        model_issue_sink sink(validator_value);
        const model_path root;
        const bool struct_ok = validate_value_structure(value, root, sink);
        if constexpr (has_non_recursive_rules<value_type>()) {
            validate_nested_field_rules(value, root, sink, allow_model_validators);
        }
        return struct_ok;
    }

    template <typename value_type>
    [[nodiscard]] static bool value_rules_valid(const value_type& value) {
        if constexpr (!has_non_recursive_rules<value_type>()) {
            return true;
        } else {
            bool valid = true;
            const model_path root;
            auto sink = model_issue_sink_access::boolean_sink(valid, root);
            validate_nested_field_rules(value, root, sink, true);
            return valid;
        }
    }

    template <typename value_type>
    [[nodiscard]] static bool value_structure_valid(const value_type& value) {
        return value_structure_valid_impl<false>(value);
    }

private:
    template <bool require_guaranteed, typename model_type>
    [[nodiscard]] static bool structure_valid_impl(const model_type& model) {
        bool valid = true;
        visit_model_fields(model, [&](const auto&, const auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            if constexpr (slot_type::required || (require_guaranteed && slot_type::guaranteed_value)) {
                if (!slot.has_value() && !(slot_type::nullable && slot.is_null())) {
                    valid = false;
                    return;
                }
            }
            if constexpr (contains_model<typename slot_type::value_type>()) {
                if (slot.has_value() && !value_structure_valid_impl<require_guaranteed>(*slot.value())) {
                    valid = false;
                }
            }
        });
        return valid;
    }

    template <bool require_guaranteed, typename value_type>
    [[nodiscard]] static bool value_structure_valid_impl(const value_type& value) {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type>) {
            return structure_valid_impl<require_guaranteed>(value);
        } else if constexpr (is_tagged_variant<t_type>) {
            return value.visit([](const auto& alt) {
                return structure_valid_impl<require_guaranteed>(alt);
            });
        } else if constexpr (is_model_sequence<t_type>) {
            using element_type = typename t_type::value_type;
            if constexpr (contains_model<element_type>()) {
                for (const auto& element : value) {
                    if (!value_structure_valid_impl<require_guaranteed>(element)) {
                        return false;
                    }
                }
            }
            return true;
        } else if constexpr (is_ruvia_map<t_type>) {
            using element_type = typename t_type::mapped_type;
            if constexpr (contains_model<element_type>()) {
                for (const auto& entry : value) {
                    if (!value_structure_valid_impl<require_guaranteed>(entry.value_)) {
                        return false;
                    }
                }
            }
            return true;
        } else {
            return true;
        }
    }

    template <typename model_type, typename sink_type>
    [[nodiscard]] static bool validate_structure(const model_type& model_value, const model_path& prefix, sink_type& sink) {
        bool valid = true;
        visit_model_fields(model_value, [&](const auto&, const auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            if constexpr (slot_type::required) {
                if (!slot.has_value() && !(slot_type::nullable && slot.is_null())) {
                    if (!slot.is_present()) {
                        const model_path path(prefix, slot.wire_name());
                        sink.add_at_path(path, "required", "is required");
                    }
                    valid = false;
                    return;
                }
            }
            if constexpr (contains_model<typename slot_type::value_type>()) {
                if (slot.has_value()) {
                    const model_path path(prefix, slot.wire_name());
                    if (!validate_value_structure(*slot.value(), path, sink)) {
                        valid = false;
                    }
                }
            }
        });
        return valid;
    }

    template <typename model_type, typename sink_type>
    static void validate_field_rules(const model_type& model_value, const model_path& prefix, sink_type& sink, bool allow_model_validators) {
        visit_model_fields(model_value, [&](const auto& descriptor, const auto& slot) {
            using descriptor_type = std::remove_cvref_t<decltype(descriptor)>;
            using value_type = typename descriptor_type::value_type;
            if constexpr (descriptor_type::has_field_rules || has_non_recursive_rules<value_type>()) {
                const model_path path(prefix, slot.wire_name());
                if constexpr (descriptor_type::has_field_rules) {
                    typename descriptor_type::rules_type{}.validate(slot.has_value(), slot.value(), path, sink);
                }
                if constexpr (has_non_recursive_rules<value_type>()) {
                    if (slot.has_value()) {
                        validate_nested_field_rules(*slot.value(), path, sink, allow_model_validators);
                    }
                }
            }
        });
        if constexpr (std::tuple_size_v<typename std::remove_cvref_t<model_type>::ruvia_model_validators_type> > 0) {
            if (allow_model_validators && structure_valid_impl<true>(model_value)) {
                run_model_level_validators(model_value, prefix, sink, model_access::model_validators<model_type>());
            }
        }
    }

    template <typename value_type, typename sink_type>
    [[nodiscard]] static bool validate_value_structure(const value_type& value, const model_path& path, sink_type& sink) {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type>) {
            return validate_structure(value, path, sink);
        } else if constexpr (is_tagged_variant<t_type>) {
            return value.visit([&](const auto& alt) {
                return validate_structure(alt, path, sink);
            });
        } else if constexpr (is_model_sequence<t_type>) {
            using element_type = typename t_type::value_type;
            bool valid = true;
            if constexpr (is_optional_v<element_type>) {
                using inner_type = typename is_optional_type<element_type>::value_type;
                if constexpr (contains_model<inner_type>()) {
                    std::size_t index = 0;
                    for (const auto& element : value) {
                        const model_path item_path(path, index++);
                        if (element && !validate_value_structure(*element, item_path, sink)) {
                            valid = false;
                        }
                    }
                }
            } else if constexpr (contains_model<element_type>()) {
                std::size_t index = 0;
                for (const auto& element : value) {
                    const model_path item_path(path, index++);
                    if (!validate_value_structure(element, item_path, sink)) {
                        valid = false;
                    }
                }
            }
            return valid;
        } else if constexpr (is_ruvia_map<t_type>) {
            using element_type = typename t_type::mapped_type;
            bool valid = true;
            if constexpr (contains_model<element_type>()) {
                for (const auto& entry : value) {
                    const model_path entry_path(path, entry.key_.view());
                    if (!validate_value_structure(entry.value_, entry_path, sink)) {
                        valid = false;
                    }
                }
            }
            return valid;
        } else {
            return true;
        }
    }

    template <typename value_type, typename sink_type>
    static void validate_nested_field_rules(const value_type& value, const model_path& path, sink_type& sink, bool allow_model_validators) {
        if constexpr (!has_non_recursive_rules<value_type>()) {
            return;
        } else {
            using t_type = std::remove_cvref_t<value_type>;
            if constexpr (is_model<t_type>) {
                validate_field_rules(value, path, sink, allow_model_validators);
            } else if constexpr (is_tagged_variant<t_type>) {
                value.visit([&](const auto& alt) {
                    validate_field_rules(alt, path, sink, allow_model_validators);
                });
            } else if constexpr (is_model_sequence<t_type>) {
                using element_type = typename t_type::value_type;
                if constexpr (is_optional_v<element_type>) {
                    using inner_type = typename is_optional_type<element_type>::value_type;
                    if constexpr (has_non_recursive_rules<inner_type>()) {
                        std::size_t index = 0;
                        for (const auto& element : value) {
                            const model_path item_path(path, index++);
                            if (element) {
                                validate_nested_field_rules(*element, item_path, sink, allow_model_validators);
                            }
                        }
                    }
                } else if constexpr (has_non_recursive_rules<element_type>()) {
                    std::size_t index = 0;
                    for (const auto& element : value) {
                        const model_path item_path(path, index++);
                        validate_nested_field_rules(element, item_path, sink, allow_model_validators);
                    }
                }
            } else if constexpr (is_ruvia_map<t_type>) {
                using element_type = typename t_type::mapped_type;
                if constexpr (has_non_recursive_rules<element_type>()) {
                    for (const auto& entry : value) {
                        const model_path entry_path(path, entry.key_.view());
                        validate_nested_field_rules(entry.value_, entry_path, sink, allow_model_validators);
                    }
                }
            }
        }
    }
};

}  // namespace ruvia::detail

namespace ruvia::detail {

template <typename... option_types>
class model_options final {
    static_assert((is_model_option<option_types>() && ... && true), "invalid model field option");
    static_assert(((is_default_rule<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_DEFAULT");
    static_assert(((is_initial_rule<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_INITIAL");
    static_assert(!(((is_default_rule<option_types>() || ... || false)) && ((is_initial_rule<option_types>() || ... || false))),
        "RUVIA_DEFAULT and RUVIA_INITIAL cannot be combined on the same model field");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_nullable> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_NULLABLE");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_omit_empty> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_OMIT_EMPTY");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_emit_null> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_EMIT_NULL");
    static_assert(!(((std::is_same_v<option_types, ::ruvia::field_omit_empty> || ... || false)) && ((std::is_same_v<option_types, ::ruvia::field_emit_null> || ... || false))),
        "RUVIA_OMIT_EMPTY and RUVIA_EMIT_NULL cannot be combined on the same model field");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_stringify_int64> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_STRINGIFY_INT64");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_decimal_number> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_DECIMAL_NUMBER");
    static_assert(((is_bytes_codec_option<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_BYTES_* codec");
    static_assert(((is_alias_option<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_ALIAS");
    static_assert(((is_wire_name_option<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one field_wire_name");

    template <typename option_type>
    [[nodiscard]] static consteval bytes_encoding extract_bytes_encoding() noexcept {
        if constexpr (is_bytes_codec_option<option_type>()) {
            return option_type::encoding;
        }
        return bytes_encoding::base64;
    }

    [[nodiscard]] static consteval bytes_encoding resolve_bytes_encoding() noexcept {
        bytes_encoding resolved = bytes_encoding::base64;
        ((is_bytes_codec_option<option_types>() ? (resolved = extract_bytes_encoding<option_types>(), 0) : 0), ...);
        return resolved;
    }

public:
    using all_options_tuple = std::tuple<option_types...>;
    static constexpr bool nullable = (std::is_same_v<option_types, ::ruvia::field_nullable> || ... || false);
    static constexpr bool primary_key = (std::is_same_v<option_types, ::ruvia::field_primary_key> || ... || false);
    static constexpr bool read_only = (is_read_only_option<option_types>() || ... || false);
    static constexpr bool raw_json = (is_raw_json_option<option_types>() || ... || false);
    static constexpr bool has_initial = (is_initial_rule<option_types>() || ... || false);
    static constexpr bool has_default = (is_default_rule<option_types>() || ... || false);
    static constexpr bool has_bytes_codec = (is_bytes_codec_option<option_types>() || ... || false);
    static constexpr bytes_encoding binary_encoding = resolve_bytes_encoding();
    static constexpr bool stringify_int64 = (std::is_same_v<option_types, ::ruvia::field_stringify_int64> || ... || false);
    static constexpr bool decimal_number = (std::is_same_v<option_types, ::ruvia::field_decimal_number> || ... || false);

    [[nodiscard]] static constexpr bool emit_null() noexcept {
        return contains_option<::ruvia::field_emit_null>();
    }

    [[nodiscard]] static constexpr bool omit_empty() noexcept {
        return contains_option<::ruvia::field_omit_empty>();
    }

    [[nodiscard]] static constexpr bool matches_alias(std::string_view key, bool case_insensitive = false) noexcept {
        if constexpr (sizeof...(option_types) != 0) {
            return (match_one_alias<option_types>(key, case_insensitive) || ...);
        } else {
            (void)key;
            (void)case_insensitive;
            return false;
        }
    }

    template <typename visitor_type>
    static constexpr void for_each_alias(visitor_type&& visitor) {
        if constexpr (sizeof...(option_types) != 0) {
            (visit_one_alias<option_types>(visitor), ...);
        } else {
            (void)visitor;
        }
    }

    template <typename consumer_type>
    static void apply_default(consumer_type&& consume) {
        if constexpr (sizeof...(option_types) != 0) {
            (apply_default_option<option_types>(consume), ...);
        } else {
            (void)consume;
        }
    }

    template <typename consumer_type>
    static void apply_initial(consumer_type&& consume) {
        if constexpr (sizeof...(option_types) != 0) {
            (apply_initial_option<option_types>(consume), ...);
        } else {
            (void)consume;
        }
    }

private:
    template <typename option_type>
    [[nodiscard]] static constexpr bool contains_option() noexcept {
        return (std::is_same_v<std::remove_cvref_t<option_types>, option_type> || ... || false);
    }

    template <typename option_type>
    [[nodiscard]] static constexpr bool match_one_alias(std::string_view key, bool case_insensitive) noexcept {
        if constexpr (is_alias_option<option_type>()) {
            for (const auto alias : option_type::names) {
                if (case_insensitive ? http_ascii_equals_ignore_case(key, alias) : (key == alias)) {
                    return true;
                }
            }
        }
        return false;
    }

    template <typename option_type, typename visitor_type>
    static constexpr void visit_one_alias(visitor_type& visitor) {
        if constexpr (is_alias_option<option_type>()) {
            for (const auto alias : option_type::names) {
                visitor(alias);
            }
        }
    }

    template <typename option_type, typename consumer_type>
    static void apply_initial_option(consumer_type& consume) {
        if constexpr (is_initial_rule<option_type>()) {
            consume(option_type::value());
        } else {
            (void)consume;
        }
    }

    template <typename option_type, typename consumer_type>
    static void apply_default_option(consumer_type& consume) {
        if constexpr (is_default_rule<option_type>()) {
            consume(option_type::value());
        } else {
            (void)consume;
        }
    }
};

}  // namespace ruvia::detail

namespace ruvia {

template <typename t_type>
class field_value_view final {
public:
    constexpr field_value_view() noexcept = default;
    explicit constexpr field_value_view(const t_type* value) noexcept :
        value_(value) {}

    [[nodiscard]] constexpr bool has_value() const noexcept {
        return value_ != nullptr;
    }
    explicit constexpr operator bool() const noexcept {
        return value_ != nullptr;
    }
    [[nodiscard]] const t_type& operator*() const RUVIA_LIFETIMEBOUND {
        return value();
    }
    [[nodiscard]] const t_type* operator->() const noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    [[nodiscard]] const t_type& value() const RUVIA_LIFETIMEBOUND {
        if (value_ == nullptr) {
            throw std::bad_optional_access();
        }
        return *value_;
    }

    template <typename fallback_type>
        requires(std::copy_constructible<t_type> && std::convertible_to<fallback_type&&, t_type>)
    [[nodiscard]] constexpr t_type value_or(fallback_type&& fallback) const {
        return value_ != nullptr ? *value_ : static_cast<t_type>(std::forward<fallback_type>(fallback));
    }

    friend bool operator==(const field_value_view& left, const field_value_view& right) {
        if (left.has_value() != right.has_value()) {
            return false;
        }
        return !left.has_value() || detail::model_values_equal(*left.value_, *right.value_);
    }
    friend bool operator==(const field_value_view& left, std::nullopt_t) noexcept {
        return !left.has_value();
    }

private:
    const t_type* value_{nullptr};
};

template <bool is_const, typename field_type, std::size_t field_count, std::size_t field_index>
class model_field_slot;

}  // namespace ruvia

namespace ruvia::detail {

template <typename field_value_type>
[[nodiscard]] field_value_type init_empty_raw_field() noexcept(detail::is_model<field_value_type> || detail::is_tagged_variant<field_value_type> || std::is_nothrow_default_constructible_v<field_value_type>) {
    if constexpr (detail::is_model<field_value_type> || detail::is_tagged_variant<field_value_type>) {
        return model_access::empty<field_value_type>();
    } else {
        return field_value_type{};
    }
}

template <typename field_type, typename value_type, typename store_type>
void store_field_value(value_type&& value, store_type&& store) {
    using raw_input_type = std::remove_cvref_t<value_type>;
    if constexpr (is_model_scalar<field_type>) {
        store(checked_model_scalar<field_type>(value));
    } else if constexpr (is_model_output_only<field_type> && !std::same_as<raw_input_type, field_type>) {
        store(field_type(std::forward<value_type>(value)));
    } else if constexpr (detail::is_ruvia_string<field_type> && std::is_same_v<raw_input_type, std::string> && std::is_rvalue_reference_v<value_type&&>) {
        field_type field;
        field.assign(std::forward<value_type>(value));
        store(std::move(field));
    } else if constexpr (detail::is_ruvia_string<field_type> && std::is_convertible_v<value_type&&, std::string_view> && !std::is_same_v<raw_input_type, field_type>) {
        if constexpr (std::is_pointer_v<raw_input_type>) {
            if (value == nullptr) {
                throw std::invalid_argument("model string value must not be null");
            }
        }
        field_type field;
        field.assign(std::string_view(std::forward<value_type>(value)));
        store(std::move(field));
    } else if constexpr (detail::is_ruvia_bytes<field_type> && !std::is_same_v<raw_input_type, field_type>) {
        field_type field;
        if constexpr (std::is_same_v<raw_input_type, std::vector<std::byte>> && std::is_rvalue_reference_v<value_type&&>) {
            field.assign(std::forward<value_type>(value));
        } else {
            field.assign(byte_view(std::forward<value_type>(value)));
        }
        store(std::move(field));
    } else if constexpr (detail::is_ruvia_uuid<field_type> && std::is_convertible_v<value_type&&, std::string_view>) {
        store(uuid(std::string_view(std::forward<value_type>(value))));
    } else if constexpr (detail::is_ruvia_decimal<field_type> && std::is_convertible_v<value_type&&, std::string_view>) {
        store(decimal(std::string_view(std::forward<value_type>(value))));
    } else if constexpr (detail::is_ruvia_decimal<field_type> && detail::is_model_integer<raw_input_type>) {
        store(decimal(value));
    } else {
        store(detail::clone_model_value(std::forward<value_type>(value)));
    }
}

template <std::size_t field_count>
struct model_bitsets final {
    std::bitset<field_count> present_{};
    std::bitset<field_count> state_{};
    std::bitset<field_count> dirty_{};

    friend bool operator==(const model_bitsets&, const model_bitsets&) noexcept = default;

    void reset() noexcept {
        present_.reset();
        state_.reset();
        dirty_.reset();
    }
};

template <>
struct model_bitsets<0> final {
    friend bool operator==(const model_bitsets&, const model_bitsets&) noexcept = default;

    void reset() noexcept {}
};

template <typename field_value_type, bool is_required, typename options_type, fixed_string wire_name_value>
class model_field final {
    static_assert(std::is_empty_v<options_type>, "model field options must be stateless metadata");
    static_assert(is_valid_utf8(wire_name_value.view()), "Ruvia model wire names must be well-formed UTF-8");
    static_assert(!(is_required && options_type::has_default), "RUVIA_DEFAULT applies only to a missing optional field; declare it with RUVIA_OPTIONAL_FIELD");
    static_assert(!options_type::stringify_int64 || std::is_same_v<field_value_type, std::int64_t> || std::is_same_v<field_value_type, std::uint64_t>, "RUVIA_STRINGIFY_INT64 requires std::int64_t or std::uint64_t");
    static_assert(!options_type::decimal_number || detail::is_ruvia_decimal<field_value_type>, "RUVIA_DECIMAL_NUMBER requires ruvia::decimal");
    static_assert(!options_type::has_bytes_codec || detail::is_ruvia_bytes<field_value_type> || [] {
        if constexpr (detail::is_ruvia_array<field_value_type> || detail::is_model_span<field_value_type>) {
            return detail::is_ruvia_bytes<typename field_value_type::value_type>;
        }
        return false;
    }(), "RUVIA_BYTES_* requires model_bytes, model_array<model_bytes> or a span of const model_bytes");

public:
    using value_type = field_value_type;
    using field_options_type = options_type;
    static constexpr auto wire_name_literal = wire_name_value;
    static constexpr bool required = is_required;
    static constexpr bool nullable = options_type::nullable;
    static constexpr bool raw_storage = is_required && !options_type::nullable &&
        (!detail::is_model_output_only<field_value_type> || std::default_initializable<field_value_type>);
    static constexpr bool guaranteed_value = (is_required || options_type::has_default) && !options_type::nullable;
    static constexpr bytes_encoding binary_encoding = options_type::binary_encoding;
    static constexpr bool stringify_int64 = options_type::stringify_int64;
    static constexpr bool decimal_number = options_type::decimal_number;
    static constexpr bool raw_json = options_type::raw_json;
    static constexpr bool read_only = options_type::read_only;
    static constexpr bool primary_key = options_type::primary_key;
    using storage_value_type = std::conditional_t<raw_storage, field_value_type, std::optional<field_value_type>>;

    model_field() noexcept(detail::is_model<field_value_type> || detail::is_tagged_variant<field_value_type> || std::is_nothrow_default_constructible_v<field_value_type>)
        requires(raw_storage)
        :
        value_(init_empty_raw_field<field_value_type>()) {}

    constexpr model_field() noexcept
        requires(!raw_storage)
    = default;

    model_field(const model_field&) = delete;
    model_field& operator=(const model_field&) = delete;
    model_field(model_field&&) noexcept = default;
    model_field& operator=(model_field&&) = default;
    ~model_field() = default;

    [[nodiscard]] static constexpr std::string_view wire_name() noexcept {
        return wire_name_value.view();
    }

    [[nodiscard]] static constexpr bool matches_wire_or_alias(std::string_view key, bool case_insensitive = false) noexcept {
        if (case_insensitive ? http_ascii_equals_ignore_case(key, wire_name_value.view()) : (key == wire_name_value.view())) {
            return true;
        }
        return options_type::matches_alias(key, case_insensitive);
    }

    [[nodiscard]] static constexpr bool emit_null() noexcept {
        return options_type::emit_null();
    }

    [[nodiscard]] static constexpr bool omit_empty() noexcept {
        return options_type::omit_empty();
    }

private:
    template <naming_convention, typename...>
    friend class model_storage;
    template <bool, typename, std::size_t, std::size_t>
    friend class ::ruvia::model_field_slot;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(detail::model_move_guard::can_own<field_value_type>)
    {
        if constexpr (raw_storage) {
            return detail::model_move_guard::owns(value_, address);
        } else {
            return value_ && detail::model_move_guard::owns(*value_, address);
        }
    }

    storage_value_type value_{};
};

}  // namespace ruvia::detail

namespace ruvia {

template <bool is_const, typename field_type, std::size_t field_count, std::size_t field_index>
class model_field_slot final {
    using field_ref_type = std::conditional_t<is_const, const field_type&, field_type&>;
    using bitsets_ref_type = std::conditional_t<is_const, const detail::model_bitsets<field_count>&, detail::model_bitsets<field_count>&>;

public:
    using value_type = typename field_type::value_type;
    using field_options_type = typename field_type::field_options_type;
    static constexpr auto wire_name_literal = field_type::wire_name_literal;
    static constexpr std::size_t index = field_index;
    static constexpr bool required = field_type::required;
    static constexpr bool nullable = field_type::nullable;
    static constexpr bool raw_storage = field_type::raw_storage;
    static constexpr bool guaranteed_value = field_type::guaranteed_value;
    static constexpr bytes_encoding binary_encoding = field_type::binary_encoding;
    static constexpr bool stringify_int64 = field_type::stringify_int64;
    static constexpr bool decimal_number = field_type::decimal_number;
    static constexpr bool raw_json = field_type::raw_json;
    static constexpr bool read_only = field_type::read_only;
    static constexpr bool primary_key = field_type::primary_key;

    model_field_slot(field_ref_type field, bitsets_ref_type bitsets) noexcept :
        field_(field),
        bitsets_(bitsets) {}

    [[nodiscard]] static constexpr std::string_view wire_name() noexcept {
        return field_type::wire_name();
    }

    [[nodiscard]] static constexpr bool matches_wire_or_alias(std::string_view key, bool case_insensitive = false) noexcept {
        return field_type::matches_wire_or_alias(key, case_insensitive);
    }

    [[nodiscard]] bool is_present() const noexcept {
        return bitsets_.present_[field_index];
    }

    [[nodiscard]] bool is_null() const noexcept {
        if constexpr (nullable) {
            return bitsets_.state_[field_index];
        } else {
            return false;
        }
    }

    [[nodiscard]] bool has_value() const noexcept {
        if constexpr (raw_storage) {
            return bitsets_.state_[field_index];
        } else {
            return field_.value_.has_value();
        }
    }

    [[nodiscard]] decltype(auto) value() const& noexcept {
        if constexpr (raw_storage) {
            return field_value_view<value_type>(has_value() ? std::addressof(field_.value_) : nullptr);
        } else if constexpr (required && !nullable) {
            return field_value_view<value_type>(has_value() ? std::addressof(*field_.value_) : nullptr);
        } else if constexpr (detail::is_model_output_view<value_type>) {
            return std::as_const(field_.value_);
        } else {
            return (field_.value_);
        }
    }
    void value() const&& = delete;

    [[nodiscard]] const value_type& direct_value() const& {
        if constexpr (raw_storage) {
            if (!has_value()) {
                throw std::logic_error("model field has no value");
            }
            return field_.value_;
        } else {
            if (!field_.value_) {
                throw std::logic_error("model field has no value");
            }
            return *field_.value_;
        }
    }
    void direct_value() const&& = delete;

    [[nodiscard]] value_type& ensure() &
        requires(!is_const && !detail::is_ruvia_json_value<value_type> && !detail::is_model_output_view<value_type> && std::default_initializable<value_type>)
    {
        if constexpr (raw_storage) {
            if (!has_value()) {
                field_.value_ = value_type{};
                bitsets_.state_[field_index] = true;
            }
            bitsets_.present_[field_index] = true;
            bitsets_.dirty_[field_index] = true;
            return field_.value_;
        } else {
            if (!field_.value_) {
                field_.value_.emplace();
            }
            if constexpr (nullable) {
                bitsets_.state_[field_index] = false;
            }
            bitsets_.present_[field_index] = true;
            bitsets_.dirty_[field_index] = true;
            return *field_.value_;
        }
    }
    value_type& ensure() &&
        requires(!is_const && !detail::is_ruvia_json_value<value_type> && !detail::is_model_output_view<value_type> && std::default_initializable<value_type>)
    = delete;

    template <typename input_type>
        requires(!is_const && (detail::safe_model_arguments<value_type, input_type&&> || (nullable && std::is_null_pointer_v<std::remove_cvref_t<input_type>>)))
    void assign(input_type&& input) {
        assign_impl<true>(std::forward<input_type>(input));
    }

    void set_null() noexcept
        requires(!is_const && nullable)
    {
        bitsets_.present_[field_index] = true;
        bitsets_.dirty_[field_index] = true;
        assign_null();
    }

    void reset() noexcept
        requires(!is_const)
    {
        bitsets_.present_[field_index] = false;
        bitsets_.dirty_[field_index] = false;
        reset_value();
    }

    void apply_initial()
        requires(!is_const)
    {
        field_options_type::apply_initial([this]<typename input_type>(input_type&& value) {
            this->assign_impl<false>(std::forward<input_type>(value));
        });
    }

    void apply_default()
        requires(!is_const)
    {
        if constexpr (field_options_type::has_default) {
            if (is_present() || has_value() || is_null()) {
                return;
            }
            field_options_type::apply_default([this]<typename input_type>(input_type&& value) {
                this->assign_impl<false>(std::forward<input_type>(value));
            });
        }
    }

    [[nodiscard]] static constexpr bool emit_null() noexcept {
        return field_type::emit_null();
    }

    [[nodiscard]] static constexpr bool omit_empty() noexcept {
        return field_type::omit_empty();
    }

    void mark_present() noexcept
        requires(!is_const)
    {
        bitsets_.present_[field_index] = true;
    }

    void mark_present_without_value() noexcept
        requires(!is_const)
    {
        bitsets_.present_[field_index] = true;
        reset_value();
    }

    void mark_null() noexcept
        requires(!is_const && nullable)
    {
        bitsets_.present_[field_index] = true;
        bitsets_.dirty_[field_index] = true;
        assign_null();
    }

    void emplace_parsed(value_type&& parsed) noexcept(raw_storage ? std::is_nothrow_move_assignable_v<value_type> : std::is_nothrow_move_constructible_v<value_type>)
        requires(!is_const && !detail::is_model_output_view<value_type>)
    {
        store_value(std::move(parsed));
        bitsets_.present_[field_index] = true;
        bitsets_.dirty_[field_index] = true;
    }

private:
    template <bool track_presence, typename input_type>
    void assign_impl(input_type&& input) {
        if constexpr (std::is_null_pointer_v<std::remove_cvref_t<input_type>>) {
            static_assert(nullable, "setting null requires RUVIA_NULLABLE");
            if constexpr (track_presence) {
                bitsets_.present_[field_index] = true;
                bitsets_.dirty_[field_index] = true;
            }
            assign_null();
        } else {
            if constexpr (detail::is_ruvia_json_value<input_type>) {
                if (input.is_null()) {
                    if constexpr (nullable) {
                        if constexpr (track_presence) {
                            bitsets_.present_[field_index] = true;
                            bitsets_.dirty_[field_index] = true;
                        }
                        assign_null();
                        return;
                    } else if constexpr (!detail::is_ruvia_json_value<value_type>) {
                        throw std::invalid_argument("setting JSON null requires RUVIA_NULLABLE");
                    }
                }
            }
            if constexpr (!std::is_lvalue_reference_v<input_type> && !std::is_const_v<input_type> &&
                detail::adopts_model_argument<value_type, input_type>) {
                detail::model_move_guard::reject_owned(input, std::addressof(field_));
            }
            detail::store_field_value<value_type>(std::forward<input_type>(input), [this](value_type&& converted) {
                store_value(std::move(converted));
                if constexpr (track_presence) {
                    bitsets_.present_[field_index] = true;
                    bitsets_.dirty_[field_index] = true;
                }
            });
        }
    }

    void reset_value() noexcept
        requires(!is_const)
    {
        if constexpr (raw_storage) {
            bitsets_.state_[field_index] = false;
            field_.value_ = detail::init_empty_raw_field<value_type>();
        } else {
            field_.value_.reset();
            if constexpr (nullable) {
                bitsets_.state_[field_index] = false;
            }
        }
    }
    void store_value(value_type&& value) noexcept(raw_storage ? std::is_nothrow_move_assignable_v<value_type> : std::is_nothrow_move_constructible_v<value_type>) {
        if constexpr (raw_storage) {
            field_.value_ = std::move(value);
            bitsets_.state_[field_index] = true;
        } else {
            field_.value_.emplace(std::move(value));
            if constexpr (nullable) {
                bitsets_.state_[field_index] = false;
            }
        }
    }

    void assign_null() noexcept
        requires(!is_const && nullable)
    {
        field_.value_.reset();
        bitsets_.state_[field_index] = true;
    }

    field_ref_type field_;
    bitsets_ref_type bitsets_;
};

}  // namespace ruvia

namespace ruvia::detail {

template <typename t_type>
using field_option_tuple_type = std::conditional_t<is_model_option<t_type>(), std::tuple<t_type>, std::tuple<>>;

template <typename t_type>
using field_rule_tuple_type = std::conditional_t<validation_rule<t_type>, std::tuple<t_type>, std::tuple<>>;

template <typename tuple_type>
struct tuple_model_options;

template <typename... ts_type>
struct tuple_model_options<std::tuple<ts_type...>> final {
    using type = model_options<ts_type...>;
};

template <typename tuple_type>
struct tuple_rules;

template <typename... ts_type>
struct tuple_rules<std::tuple<ts_type...>> final {
    using type = rules<ts_type...>;
};

template <fixed_string fallback>
[[nodiscard]] consteval auto resolve_field_wire_name() {
    return fallback;
}

template <fixed_string fallback, typename item_type, typename... rest_types>
[[nodiscard]] consteval auto resolve_field_wire_name() {
    if constexpr (is_wire_name_option<item_type>()) {
        return item_type::name;
    } else {
        return resolve_field_wire_name<fallback, rest_types...>();
    }
}

}  // namespace ruvia::detail

namespace ruvia {

// Shared base of required_field / optional_field; all members are static schema metadata.
template <bool is_required, fixed_string field_source_name, typename field_value_type, typename... item_types>
class field_descriptor {
    static_assert(((detail::is_model_option<item_types>() || validation_rule<item_types>) && ... && true),
        "required_field/optional_field (RUVIA_REQUIRED_FIELD/RUVIA_OPTIONAL_FIELD) accept field options and validation rules");

public:
    using value_type = field_value_type;
    using options_type = typename detail::tuple_model_options<decltype(std::tuple_cat(std::tuple<>{}, std::declval<detail::field_option_tuple_type<item_types>>()...))>::type;
    using rules_type = typename detail::tuple_rules<decltype(std::tuple_cat(std::tuple<>{}, std::declval<detail::field_rule_tuple_type<item_types>>()...))>::type;

    static constexpr auto source_name = field_source_name;
    static constexpr bool explicit_wire = (detail::is_wire_name_option<item_types>() || ... || false);
    static constexpr auto wire_name = detail::resolve_field_wire_name<field_source_name, item_types...>();

    template <naming_convention model_naming>
    static constexpr auto effective_wire_name_value = [] {
        if constexpr (explicit_wire) {
            return wire_name;
        } else {
            return detail::apply_naming_convention<field_source_name, model_naming>();
        }
    }();

    template <naming_convention model_naming>
    using field_for_naming = detail::model_field<field_value_type, is_required, options_type, effective_wire_name_value<model_naming>>;

    static constexpr bool required = is_required;
    static constexpr bool nullable = options_type::nullable;
    static constexpr bool guaranteed_value = (is_required || options_type::has_default) && !options_type::nullable;
    static constexpr bool has_field_rules = !std::is_same_v<rules_type, detail::rules<>>;

    static_assert(!has_field_rules || !(detail::is_ruvia_json_value<field_value_type> || detail::is_ruvia_json_object<field_value_type>), "json_value/json_object are dynamic content, not typed field validation schemas");
};

template <fixed_string field_name, typename field_value_type, typename... item_types>
struct required_field final : field_descriptor<true, field_name, field_value_type, item_types...> {};

template <fixed_string field_name, typename field_value_type, typename... item_types>
struct optional_field final : field_descriptor<false, field_name, field_value_type, item_types...> {};

}  // namespace ruvia

namespace ruvia::detail {

template <typename item_type>
[[nodiscard]] constexpr bool is_field_descriptor() noexcept {
    return !is_model_level_option<item_type>() && requires { typename std::remove_cvref_t<item_type>::options_type; };
}

template <typename item_type>
using model_descriptor_tuple_type = std::conditional_t<is_field_descriptor<item_type>(), std::tuple<item_type>, std::tuple<>>;

template <typename item_type>
using model_validator_tuple_type = std::conditional_t<is_model_level_validate<item_type>(), std::tuple<item_type>, std::tuple<>>;

template <typename item_type>
using model_level_option_tuple_type = std::conditional_t<is_model_level_option<item_type>(), std::tuple<item_type>, std::tuple<>>;

template <typename item_type>
using model_extension_tuple_type = std::conditional_t<is_model_extension_option<item_type>(), std::tuple<item_type>, std::tuple<>>;

template <typename... item_types>
struct extract_model_schema;

template <typename tuple_type>
struct tuple_to_model_schema;
template <typename... descriptor_types>
struct tuple_to_model_schema<std::tuple<descriptor_types...>> final {
    using type = model_schema<descriptor_types...>;
};

template <typename... item_types>
struct extract_model_schema final {
    static_assert(((is_field_descriptor<item_types>() || is_model_level_option<item_types>()) && ... && true),
        "RUVIA_MODEL arguments must be field descriptors or model-level options");
    static_assert(((is_model_level_naming<item_types>() ? 1 : 0) + ... + 0) <= 1, "RUVIA_MODEL accepts at most one RUVIA_MODEL_NAMING");

    template <typename t_type>
    [[nodiscard]] static consteval naming_convention one_naming() noexcept {
        if constexpr (is_model_level_naming<t_type>()) {
            return t_type::convention;
        }
        return naming_convention::identity;
    }

    [[nodiscard]] static consteval naming_convention resolve_naming() noexcept {
        naming_convention resolved = naming_convention::identity;
        ((is_model_level_naming<item_types>() ? (resolved = one_naming<item_types>(), 0) : 0), ...);
        return resolved;
    }

    static constexpr naming_convention naming = resolve_naming();
    using descriptors_tuple = decltype(std::tuple_cat(std::tuple<>{}, std::declval<model_descriptor_tuple_type<item_types>>()...));
    using schema_type = typename tuple_to_model_schema<descriptors_tuple>::type;
    using validators_tuple = decltype(std::tuple_cat(std::tuple<>{}, std::declval<model_validator_tuple_type<item_types>>()...));
    using model_options_tuple = decltype(std::tuple_cat(std::tuple<>{}, std::declval<model_level_option_tuple_type<item_types>>()...));
    using extensions_tuple = decltype(std::tuple_cat(std::tuple<>{}, std::declval<model_extension_tuple_type<item_types>>()...));
};

template <typename... ext_types>
class model_extension_storage final {
    using slot_tuple = std::tuple<typename ext_types::ruvia_model_extension_slot_type...>;

    template <fixed_string target_name>
    [[nodiscard]] static consteval std::size_t index_of() noexcept {
        const std::array<std::string_view, sizeof...(ext_types)> names{ext_types::name.view()...};
        return fixed_name_index(names, target_name.view());
    }

public:
    static constexpr std::size_t count = sizeof...(ext_types);

    template <fixed_string target_name>
    static constexpr bool has_name = (std::size_t{target_name == ext_types::name} + ... + 0) == 1;

    model_extension_storage() noexcept = default;
    model_extension_storage(const model_extension_storage&) = delete;
    model_extension_storage& operator=(const model_extension_storage&) = delete;
    model_extension_storage(model_extension_storage&&) noexcept = default;
    model_extension_storage& operator=(model_extension_storage&&) noexcept = default;
    ~model_extension_storage() = default;

    [[nodiscard]] model_extension_storage clone_storage() const {
        return clone_impl(std::index_sequence_for<ext_types...>{});
    }

    friend bool operator==(const model_extension_storage& left, const model_extension_storage& right) {
        return equal_impl(left, right, std::index_sequence_for<ext_types...>{});
    }

    template <fixed_string target_name>
    [[nodiscard]] auto& slot_by_name() & noexcept {
        return std::get<index_of<target_name>()>(slots_);
    }

    template <fixed_string target_name>
    [[nodiscard]] const auto& slot_by_name() const& noexcept {
        return std::get<index_of<target_name>()>(slots_);
    }

    template <typename visitor_type>
    void visit(visitor_type&& visitor) {
        visit_impl(visitor, std::index_sequence_for<ext_types...>{});
    }

    template <typename visitor_type>
    void visit(visitor_type&& visitor) const {
        visit_impl(visitor, std::index_sequence_for<ext_types...>{});
    }

private:
    template <std::size_t... indices>
    [[nodiscard]] model_extension_storage clone_impl(std::index_sequence<indices...>) const {
        model_extension_storage copy;
        ((std::get<indices>(copy.slots_) = std::get<indices>(slots_).clone()), ...);
        return copy;
    }

    template <std::size_t... indices>
    [[nodiscard]] static bool equal_impl(const model_extension_storage& left, const model_extension_storage& right, std::index_sequence<indices...>) {
        return (std::get<indices>(left.slots_).equal(std::get<indices>(right.slots_)) && ...);
    }

    template <typename visitor_type, std::size_t... indices>
    void visit_impl(visitor_type& visitor, std::index_sequence<indices...>) {
        (visitor(ext_types{}, std::get<indices>(slots_)), ...);
    }

    template <typename visitor_type, std::size_t... indices>
    void visit_impl(visitor_type& visitor, std::index_sequence<indices...>) const {
        (visitor(ext_types{}, std::get<indices>(slots_)), ...);
    }

    slot_tuple slots_{};
};

template <>
class model_extension_storage<> final {
public:
    static constexpr std::size_t count = 0;

    template <fixed_string>
    static constexpr bool has_name = false;

    [[nodiscard]] model_extension_storage clone_storage() const noexcept {
        return {};
    }

    friend bool operator==(model_extension_storage, model_extension_storage) noexcept {
        return true;
    }

    template <typename visitor_type>
    void visit(visitor_type&&) const noexcept {}
};

template <typename tuple_type>
struct make_model_extension_storage;
template <typename... ext_types>
struct make_model_extension_storage<std::tuple<ext_types...>> final {
    using type = model_extension_storage<ext_types...>;
};

template <typename descriptors_tuple, typename extensions_tuple>
struct unique_model_and_extension_names;
template <typename... descriptor_types, typename... ext_types>
struct unique_model_and_extension_names<std::tuple<descriptor_types...>, std::tuple<ext_types...>> final {
    static consteval bool check() {
        const std::array<std::string_view, sizeof...(descriptor_types) + sizeof...(ext_types)> names{
            descriptor_types::source_name.view()...,
            ext_types::name.view()...,
        };
        return fixed_names_distinct(names);
    }
    static constexpr bool value = check();
};

template <typename tuple_type, naming_convention naming>
struct make_model_storage_from_tuple;
template <naming_convention naming, typename... descriptor_types>
struct make_model_storage_from_tuple<std::tuple<descriptor_types...>, naming> final {
    using type = model_storage<naming, descriptor_types...>;
};

template <typename... descriptor_types>
consteval void validate_model_schema(model_schema<descriptor_types...>) {
    static_assert((detail::is_model_field<typename descriptor_types::value_type> && ...), "model fields must use Ruvia values or nested models");
}

template <fixed_string field, typename... descriptor_types>
[[nodiscard]] consteval std::size_t model_field_index() {
    static_assert((std::size_t{field == descriptor_types::source_name} + ... + 0) == 1, "unknown or duplicate Ruvia model field");
    const std::array<std::string_view, sizeof...(descriptor_types)> names{descriptor_types::source_name.view()...};
    return fixed_name_index(names, field.view());
}

template <typename... descriptor_types>
[[nodiscard]] consteval bool unique_model_field_names() {
    const std::array<std::string_view, sizeof...(descriptor_types)> names{descriptor_types::source_name.view()...};
    return fixed_names_distinct(names);
}

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval bool unique_model_wire_and_alias_names() {
    std::size_t total = 0;
    ((total += 1, descriptor_types::options_type::for_each_alias([&total](std::string_view) {
        ++total;
    })),
        ...);
    std::vector<std::string_view> all;
    all.reserve(total);
    bool valid_utf8 = true;
    ((all.push_back(descriptor_types::template effective_wire_name_value<model_naming>.view()),
         descriptor_types::options_type::for_each_alias([&](std::string_view alias) {
        if (alias.empty() || !is_valid_utf8(alias)) {
            valid_utf8 = false;
        }
        all.push_back(alias);
    })),
        ...);
    if (!valid_utf8) {
        return false;
    }
    for (std::size_t left = 0; left < all.size(); ++left) {
        for (std::size_t right = left + 1; right < all.size(); ++right) {
            if (all[left] == all[right]) {
                return false;
            }
        }
    }
    return true;
}

template <naming_convention model_naming, typename... descriptor_types>
class model_storage final {
    using field_tuple = std::tuple<typename descriptor_types::template field_for_naming<model_naming>...>;
    static constexpr std::size_t field_count_value = sizeof...(descriptor_types);

public:
    static constexpr bool has_initial = (descriptor_types::options_type::has_initial || ... || false);
    static constexpr bool has_default = (descriptor_types::options_type::has_default || ... || false);

    model_storage() noexcept(std::is_nothrow_default_constructible_v<field_tuple>) {
        static_assert(unique_model_field_names<descriptor_types...>(), "Ruvia model source field names must be unique");
        static_assert(unique_model_wire_and_alias_names<model_naming, descriptor_types...>(), "Ruvia model wire and alias names must be unique and well-formed UTF-8");
    }

    model_storage(const model_storage&) = delete;
    model_storage& operator=(const model_storage&) = delete;

    model_storage(model_storage&& other) noexcept :
        fields_(std::move(other.fields_)),
        bitsets_(other.bitsets_) {
        reset_moved_fields(other);
    }

    friend bool operator==(const model_storage& left, const model_storage& right) {
        return fields_equal<0>(left, right);
    }

    model_storage& operator=(model_storage&& other) {
        if (this != &other) {
            detail::model_move_guard::reject_owned(other, this);
            model_storage moved(std::move(other));
            fields_ = std::move(moved.fields_);
            bitsets_ = moved.bitsets_;
            moved.bitsets_.reset();
        }
        return *this;
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const& RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        const auto& stored = std::get<index>(fields_);
        if constexpr (slot_type::raw_storage) {
            if (!bitsets_.state_[index]) {
                throw std::logic_error("model field has no value");
            }
            return (stored.value_);
        } else if constexpr (slot_type::guaranteed_value) {
            if (!stored.value_) {
                throw std::logic_error("model field has no value");
            }
            return *stored.value_;
        } else {
            return (stored.value_);
        }
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] decltype(auto) optional() const& noexcept RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        const auto source = slot<index>();
        return source.value();
    }

    template <fixed_string field>
    decltype(auto) optional() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] decltype(auto) take() && {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        using value_type = typename slot_type::value_type;
        auto source = slot<index>();
        if (!source.has_value()) {
            if constexpr (slot_type::guaranteed_value) {
                throw std::logic_error("model field has no value");
            } else {
                source.reset();
                return std::optional<value_type>{};
            }
        }
        auto& stored = std::get<index>(fields_).value_;
        if constexpr (slot_type::guaranteed_value && !slot_type::raw_storage) {
            value_type taken(std::move(*stored));
            source.reset();
            return taken;
        } else {
            auto taken = std::move(stored);
            source.reset();
            return taken;
        }
    }

    template <fixed_string field>
    static constexpr bool has_field = (std::size_t{field == descriptor_types::source_name} + ... + 0) == 1;

    template <fixed_string field>
    [[nodiscard]] const auto* try_get() const& noexcept RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        const auto& stored = std::get<index>(fields_);
        if constexpr (slot_type::raw_storage) {
            return bitsets_.state_[index] ? std::addressof(stored.value_) : nullptr;
        } else {
            return stored.value_ ? std::addressof(*stored.value_) : nullptr;
        }
    }

    template <std::size_t index>
    [[nodiscard]] decltype(auto) take_direct() && {
        using slot_type = std::tuple_element_t<index, field_tuple>;
        using value_type = typename slot_type::value_type;
        auto source = slot<index>();
        if (!source.has_value()) {
            throw std::logic_error("model field has no value");
        }
        auto& stored = std::get<index>(fields_).value_;
        if constexpr (slot_type::raw_storage) {
            value_type taken(std::move(stored));
            source.reset();
            return taken;
        } else {
            value_type taken(std::move(*stored));
            source.reset();
            return taken;
        }
    }

    template <fixed_string field>
    [[nodiscard]] bool is_present() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        return bitsets_.present_[index];
    }

    template <fixed_string field>
    [[nodiscard]] bool is_dirty() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        return bitsets_.dirty_[index];
    }

    [[nodiscard]] bool is_dirty() const noexcept {
        if constexpr (field_count_value == 0) {
            return false;
        } else {
            return bitsets_.dirty_.any();
        }
    }

    [[nodiscard]] bool is_column_dirty(std::size_t index) const noexcept {
        if constexpr (field_count_value == 0) {
            (void)index;
            return false;
        } else {
            return index < field_count_value && bitsets_.dirty_[index];
        }
    }

    template <fixed_string field>
    void mark_dirty() & noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        bitsets_.dirty_[index] = true;
    }

    void clear_dirty() & noexcept {
        if constexpr (field_count_value > 0) {
            bitsets_.dirty_.reset();
        }
    }

    template <fixed_string field>
    void clear_dirty() & noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        bitsets_.dirty_[index] = false;
    }

    template <fixed_string field>
    [[nodiscard]] bool is_null() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        if constexpr (slot_type::nullable) {
            return bitsets_.state_[index];
        } else {
            return false;
        }
    }

    template <fixed_string field>
    [[nodiscard]] bool has_value() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        if constexpr (slot_type::raw_storage) {
            return bitsets_.state_[index];
        } else {
            return std::get<index>(fields_).value_.has_value();
        }
    }

    template <fixed_string field, typename value_type>
        requires requires(model_field_slot<false, std::tuple_element_t<model_field_index<field, descriptor_types...>(), field_tuple>, field_count_value, model_field_index<field, descriptor_types...>()>& s, value_type&& value) {
            s.assign(std::forward<value_type>(value));
        }
    void set(value_type&& value) & {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        slot<index>().assign(std::forward<value_type>(value));
    }

    template <fixed_string field>
        requires(std::tuple_element_t<model_field_index<field, descriptor_types...>(), std::tuple<descriptor_types...>>::nullable)
    void set_null() & noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        slot<index>().set_null();
    }

    template <fixed_string field>
        requires requires(model_field_slot<false, std::tuple_element_t<model_field_index<field, descriptor_types...>(), field_tuple>, field_count_value, model_field_index<field, descriptor_types...>()>& s) { s.ensure(); }
    [[nodiscard]] decltype(auto) ensure() & RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        auto slot_ref = slot<index>();
        return slot_ref.ensure();
    }

    template <fixed_string field>
    void reset() & noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        slot<index>().reset();
    }

    template <std::size_t index>
    [[nodiscard]] auto slot() & noexcept {
        using field_type = std::tuple_element_t<index, field_tuple>;
        return model_field_slot<false, field_type, field_count_value, index>(std::get<index>(fields_), bitsets_);
    }

    template <std::size_t index>
    [[nodiscard]] auto slot() const& noexcept {
        using field_type = std::tuple_element_t<index, field_tuple>;
        return model_field_slot<true, field_type, field_count_value, index>(std::get<index>(fields_), bitsets_);
    }

    [[nodiscard]] model_storage clone_storage() const {
        model_storage copy;
        copy.bitsets_ = bitsets_;
        clone_fields<0>(copy);
        return copy;
    }

    void apply_initial() {
        apply_initial_impl(std::index_sequence_for<descriptor_types...>{});
    }

private:
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires((detail::model_move_guard::can_own<typename descriptor_types::value_type> || ...))
    {
        return std::apply([address](const auto&... field) {
            return (detail::model_move_guard::owns(field, address) || ... || false);
        }, fields_);
    }

    template <std::size_t index>
    [[nodiscard]] static bool fields_equal(const model_storage& left, const model_storage& right) {
        if constexpr (index == field_count_value) {
            (void)left;
            (void)right;
            return true;
        } else {
            const auto lhs = left.slot<index>();
            const auto rhs = right.slot<index>();
            if (lhs.is_null() != rhs.is_null() || lhs.has_value() != rhs.has_value()) {
                return false;
            }
            if (lhs.has_value() && !model_values_equal(*lhs.value(), *rhs.value())) {
                return false;
            }
            return fields_equal<index + 1>(left, right);
        }
    }

    template <std::size_t index>
    void clone_fields(model_storage& target) const {
        if constexpr (index < field_count_value) {
            using slot_type = std::tuple_element_t<index, field_tuple>;
            const auto& source_field = std::get<index>(fields_);
            auto& target_field = std::get<index>(target.fields_);
            if constexpr (slot_type::raw_storage) {
                if (bitsets_.state_[index]) {
                    target_field.value_ = detail::clone_model_value(source_field.value_);
                }
            } else {
                if (source_field.value_) {
                    target_field.value_.emplace(detail::clone_model_value(*source_field.value_));
                }
            }
            clone_fields<index + 1>(target);
        } else {
            (void)target;
        }
    }

    template <std::size_t... indices>
    void apply_initial_impl(std::index_sequence<indices...>) {
        (slot<indices>().apply_initial(), ...);
    }

    template <std::size_t index>
    static void reset_moved_field(model_storage& target) noexcept {
        using slot_type = std::tuple_element_t<index, field_tuple>;
        using value_type = typename slot_type::value_type;
        if constexpr (!slot_type::raw_storage) {
            std::get<index>(target.fields_).value_.reset();
        } else if constexpr (!detail::is_model<value_type>) {
            // A nested model's move constructor already reset its own fields.
            std::get<index>(target.fields_).value_ = init_empty_raw_field<value_type>();
        }
    }

    template <std::size_t... indices>
    static void reset_moved_fields_impl(model_storage& target, std::index_sequence<indices...>) noexcept {
        (reset_moved_field<indices>(target), ...);
    }

    static void reset_moved_fields(model_storage& target) noexcept {
        target.bitsets_.reset();
        reset_moved_fields_impl(target, std::index_sequence_for<descriptor_types...>{});
    }

    field_tuple fields_;
    [[no_unique_address]] model_bitsets<field_count_value> bitsets_{};
};

}  // namespace ruvia::detail

namespace ruvia {

// CRTP schema host behind RUVIA_MODEL: declare `struct name final : model_base<name, items...> {};`
// where items are required_field / optional_field descriptors and model-level options. The derived
// type adds no data members or constructors so it stays an aggregate over this base.
template <typename derived_type, typename... item_types>
class model_base {
    using extracted_type = detail::extract_model_schema<item_types...>;
    using storage_type = typename detail::make_model_storage_from_tuple<typename extracted_type::descriptors_tuple, extracted_type::naming>::type;
    using extension_storage_type = typename detail::make_model_extension_storage<typename extracted_type::extensions_tuple>::type;

    template <fixed_string field>
    static constexpr bool is_field_name = storage_type::template has_field<field>;
    template <fixed_string field>
    static constexpr bool is_extension_name = extension_storage_type::template has_name<field>;

public:
    static constexpr naming_convention ruvia_model_naming = extracted_type::naming;
    using ruvia_model_schema_type = typename extracted_type::schema_type;
    using ruvia_model_validators_type = typename extracted_type::validators_tuple;
    using ruvia_model_options_type = typename extracted_type::model_options_tuple;
    using ruvia_model_extensions_type = typename extracted_type::extensions_tuple;

    model_base() noexcept(!storage_type::has_initial && std::is_nothrow_default_constructible_v<storage_type>) {
        check_schema();
        if constexpr (storage_type::has_initial) {
            fields_.apply_initial();
        }
    }

    model_base(const model_base&) = delete;
    model_base& operator=(const model_base&) = delete;
    model_base(model_base&&) noexcept = default;
    model_base& operator=(model_base&&) = default;
    ~model_base() = default;

    [[nodiscard]] derived_type clone() const {
        return from_storage(fields_.clone_storage(), extensions_.clone_storage());
    }

    // A defaulted comparison would look up field operators while recursive
    // alternatives may still be incomplete. Defer that lookup until use.
    friend bool operator==(const model_base& left, const model_base& right) {
        return left.fields_ == right.fields_ && left.extensions_ == right.extensions_;
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const& RUVIA_LIFETIMEBOUND {
        if constexpr (is_extension_name<field>) {
            return extensions_.template slot_by_name<field>().get();
        } else {
            return fields_.template get<field>();
        }
    }
    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] const auto* try_get() const& noexcept RUVIA_LIFETIMEBOUND {
        if constexpr (is_extension_name<field>) {
            return extensions_.template slot_by_name<field>().try_get();
        } else {
            return fields_.template try_get<field>();
        }
    }
    template <fixed_string field>
    const auto* try_get() const&& = delete;

    template <fixed_string field, typename fallback_type>
    [[nodiscard]] auto get_or(fallback_type&& fallback) const {
        using value_type = std::remove_cvref_t<decltype(*try_get<field>())>;
        static_assert(std::same_as<std::remove_cvref_t<fallback_type>, value_type> || std::constructible_from<value_type, fallback_type&&>);
        if (const auto* value = try_get<field>()) {
            return detail::clone_model_value(*value);
        }
        if constexpr (std::same_as<std::remove_cvref_t<fallback_type>, value_type> && !std::same_as<fallback_type, value_type>) {
            return detail::clone_model_value(fallback);
        } else {
            return value_type(std::forward<fallback_type>(fallback));
        }
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) optional() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_.template optional<field>();
    }
    template <fixed_string field>
    decltype(auto) optional() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] decltype(auto) take() && {
        if constexpr (is_extension_name<field>) {
            return std::move(extensions_.template slot_by_name<field>()).take();
        } else {
            return std::move(fields_).template take<field>();
        }
    }

    template <fixed_string field>
    [[nodiscard]] bool is_present() const noexcept {
        if constexpr (is_extension_name<field>) {
            return extensions_.template slot_by_name<field>().is_present();
        } else {
            return fields_.template is_present<field>();
        }
    }

    template <fixed_string field>
    [[nodiscard]] bool is_null() const noexcept {
        if constexpr (is_extension_name<field>) {
            return extensions_.template slot_by_name<field>().is_null();
        } else {
            return fields_.template is_null<field>();
        }
    }

    template <fixed_string field>
    [[nodiscard]] bool has_value() const noexcept {
        if constexpr (is_extension_name<field>) {
            return extensions_.template slot_by_name<field>().has_value();
        } else {
            return fields_.template has_value<field>();
        }
    }

    [[nodiscard]] bool is_dirty() const noexcept {
        return fields_.is_dirty();
    }

    template <fixed_string field>
    [[nodiscard]] bool is_dirty() const noexcept {
        return fields_.template is_dirty<field>();
    }

    [[nodiscard]] bool is_column_dirty(std::size_t index) const noexcept {
        return fields_.is_column_dirty(index);
    }

    template <fixed_string field>
    derived_type& mark_dirty() & noexcept RUVIA_LIFETIMEBOUND {
        fields_.template mark_dirty<field>();
        return static_cast<derived_type&>(*this);
    }

    derived_type& clear_dirty() & noexcept RUVIA_LIFETIMEBOUND {
        fields_.clear_dirty();
        return static_cast<derived_type&>(*this);
    }

    template <fixed_string field>
    derived_type& clear_dirty() & noexcept RUVIA_LIFETIMEBOUND {
        fields_.template clear_dirty<field>();
        return static_cast<derived_type&>(*this);
    }

    template <fixed_string field, typename value_type>
        requires(is_extension_name<field> || requires(storage_type& storage, value_type&& value) { storage.template set<field>(std::forward<value_type>(value)); })
    derived_type& set(value_type&& value) & RUVIA_LIFETIMEBOUND {
        if constexpr (is_extension_name<field>) {
            extensions_.template slot_by_name<field>().set(std::forward<value_type>(value));
        } else {
            fields_.template set<field>(std::forward<value_type>(value));
        }
        return static_cast<derived_type&>(*this);
    }

    template <fixed_string field>
        requires(
            (is_extension_name<field> && requires(extension_storage_type& ext) { ext.template slot_by_name<field>().set_null(); }) ||
            (!is_extension_name<field> && requires(storage_type& storage) { storage.template set_null<field>(); }))
    derived_type& set_null() & noexcept RUVIA_LIFETIMEBOUND {
        if constexpr (is_extension_name<field>) {
            extensions_.template slot_by_name<field>().set_null();
        } else {
            fields_.template set_null<field>();
        }
        return static_cast<derived_type&>(*this);
    }

    template <fixed_string field>
        requires(
            (is_extension_name<field> && requires(extension_storage_type& ext) { ext.template slot_by_name<field>().ensure(); }) ||
            (!is_extension_name<field> && requires(storage_type& storage) { storage.template ensure<field>(); }))
    [[nodiscard]] decltype(auto) ensure() & RUVIA_LIFETIMEBOUND {
        if constexpr (is_extension_name<field>) {
            return extensions_.template slot_by_name<field>().ensure();
        } else {
            return fields_.template ensure<field>();
        }
    }

    template <fixed_string field>
        requires(is_extension_name<field> || is_field_name<field>)
    derived_type& reset() & noexcept RUVIA_LIFETIMEBOUND {
        if constexpr (is_extension_name<field>) {
            extensions_.template slot_by_name<field>().reset();
        } else {
            fields_.template reset<field>();
        }
        return static_cast<derived_type&>(*this);
    }

private:
    friend struct detail::model_access;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(detail::model_move_guard::can_own<storage_type>)
    {
        return detail::model_move_guard::owns(fields_, address);
    }

    explicit model_base(detail::empty_model_tag) noexcept(std::is_nothrow_default_constructible_v<storage_type>) {
        check_schema();
    }

    model_base(storage_type&& fields, extension_storage_type&& extensions) noexcept :
        fields_(std::move(fields)),
        extensions_(std::move(extensions)) {}

    // Deferred to member bodies: the derived type and recursive field types are complete only there.
    static void check_schema() noexcept {
        static_assert(std::is_base_of_v<model_base, derived_type> && std::is_aggregate_v<derived_type> && sizeof(derived_type) == sizeof(model_base),
            "model_base requires `struct name final : model_base<name, ...> {};` without data members or constructors");
        static_assert(detail::unique_model_and_extension_names<typename extracted_type::descriptors_tuple, typename extracted_type::extensions_tuple>::value,
            "RUVIA_MODEL field and extension names must be unique");
        detail::validate_model_schema(ruvia_model_schema_type{});
    }

    [[nodiscard]] static derived_type make_empty() noexcept(std::is_nothrow_default_constructible_v<storage_type>) {
        return derived_type{model_base(detail::empty_model_tag{})};
    }

    [[nodiscard]] static derived_type from_storage(storage_type&& fields, extension_storage_type&& extensions) {
        return derived_type{model_base(std::move(fields), std::move(extensions))};
    }

    storage_type fields_;
    [[no_unique_address]] extension_storage_type extensions_{};
};

template <ruvia_model model_type>
void validate_model(const model_type& model, validator& out) {
    detail::model_validation_access::validate_model(model, out);
}

namespace detail {

[[nodiscard]] model_parse_error make_model_validation_error(bool structure_valid, std::vector<validation_issue>&& issues);

template <typename t_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> finish_model_parse(t_type&& value, std::vector<validation_issue>&& parse_issues = {}, bool force_invalid_format = false) {
    validator checks;
    const bool allow_model_validators = !force_invalid_format && parse_issues.empty();
    bool structure_valid = allow_model_validators;
    if constexpr (model_validation_access::contains_model<t_type>()) {
        if (!model_validation_access::validate_value(value, checks, allow_model_validators)) {
            structure_valid = false;
        }
    }
    model_validation_access::prepend_issues(checks, std::move(parse_issues));
    if (!checks.ok()) {
        return tl::unexpected(make_model_validation_error(structure_valid, std::move(checks).take_issues()));
    }
    return std::move(value);
}

}  // namespace detail

namespace detail {

template <typename t_type>
struct default_constant_provider final {
    t_type value_;

    [[nodiscard]] constexpr t_type operator()() const noexcept {
        return value_;
    }
};

template <std::size_t n>
struct default_text_provider final {
    fixed_string<n> value_;

    [[nodiscard]] constexpr std::string_view operator()() const noexcept {
        return value_.view();
    }
};

template <typename t_type>
[[nodiscard]] consteval auto make_constant_default_provider(t_type value) noexcept {
    return default_constant_provider<t_type>{value};
}

template <std::size_t n>
[[nodiscard]] consteval auto make_constant_default_provider(const char (&text)[n]) noexcept {
    return default_text_provider<n>{fixed_string<n>(text)};
}

}  // namespace detail

}  // namespace ruvia

// Field options & codecs.
// External-linkage default/initial providers (no anonymous closure types,
// avoiding cross-TU ODR/subobject-linkage issues in headers).
// - RUVIA_DEFAULT_VALUE / RUVIA_INITIAL_VALUE: constant scalars, enums, nullptr, string literals.
// - RUVIA_DEFAULT_FN / RUVIA_INITIAL_FN: named external-linkage provider function or structural functor.
#define RUVIA_DEFAULT_VALUE(value) \
    ::ruvia::field_default<::ruvia::detail::make_constant_default_provider(value)>
#define RUVIA_DEFAULT_FN(fn) \
    ::ruvia::field_default<(fn)>
#define RUVIA_INITIAL_VALUE(value) \
    ::ruvia::field_initial<::ruvia::detail::make_constant_default_provider(value)>
#define RUVIA_INITIAL_FN(fn) \
    ::ruvia::field_initial<(fn)>
#define RUVIA_NULLABLE ::ruvia::field_nullable
#define RUVIA_OMIT_EMPTY ::ruvia::field_omit_empty
#define RUVIA_EMIT_NULL ::ruvia::field_emit_null
#define RUVIA_STRINGIFY_INT64 ::ruvia::field_stringify_int64
#define RUVIA_DECIMAL_NUMBER ::ruvia::field_decimal_number
#define RUVIA_PK ::ruvia::field_primary_key
#define RUVIA_RAW_JSON ::ruvia::field_raw_json
#define RUVIA_BYTES_BASE64 ::ruvia::field_bytes_encoding<::ruvia::bytes_encoding::base64>
#define RUVIA_BYTES_BASE64URL ::ruvia::field_bytes_encoding<::ruvia::bytes_encoding::base64url>
#define RUVIA_BYTES_HEX ::ruvia::field_bytes_encoding<::ruvia::bytes_encoding::hex>
#define RUVIA_ALIAS(...) ::ruvia::field_aliases<__VA_ARGS__>

// Model-level options inside RUVIA_MODEL(...).
// `fn` must be an external-linkage function or structural callable (no anonymous lambda NTTP).
#define RUVIA_MODEL_NAMING(convention) ::ruvia::model_naming_option<convention>
#define RUVIA_MODEL_VALIDATE(fn) ::ruvia::model_validate_option<(fn)>

// Field declarations.
#define RUVIA_REQUIRED_FIELD(field, type, ...) ::ruvia::required_field<::ruvia::fixed_string{#field}, type __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_REQUIRED_FIELD_NAME(wire_name, field, type, ...) ::ruvia::required_field<::ruvia::fixed_string{#field}, type, ::ruvia::field_wire_name<::ruvia::fixed_string{wire_name}> __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_OPTIONAL_FIELD(field, type, ...) ::ruvia::optional_field<::ruvia::fixed_string{#field}, type __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_OPTIONAL_FIELD_NAME(wire_name, field, type, ...) ::ruvia::optional_field<::ruvia::fixed_string{#field}, type, ::ruvia::field_wire_name<::ruvia::fixed_string{wire_name}> __VA_OPT__(, ) __VA_ARGS__>

#define RUVIA_MODEL(t_type, ...) \
    struct t_type final : ::ruvia::model_base<t_type __VA_OPT__(, ) __VA_ARGS__> {}

// Declares a class-template RUVIA_MODEL. Example:
//   template <typename T>
//   RUVIA_TEMPLATE_MODEL(api_response, api_response<T>,
//       RUVIA_REQUIRED_FIELD(code, std::int32_t),
//       RUVIA_OPTIONAL_FIELD(data, T)
//   );
#define RUVIA_TEMPLATE_MODEL(name, self_type, ...) \
    struct name final : ::ruvia::model_base<self_type __VA_OPT__(, ) __VA_ARGS__> {}
