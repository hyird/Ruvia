#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <memory>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/entity_storage.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_containers.h"
#include "ruvia/model_json.h"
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

// Output-only fields. Their owner and all referenced storage must stay stable
// until the enclosing model has been serialized.
template <any_entity entity_type>
class entity_view final {
public:
    explicit entity_view(const entity_type& source RUVIA_LIFETIMEBOUND) noexcept :
        source_(std::addressof(source)) {}
    entity_view(const entity_type&&) = delete;

    [[nodiscard]] const entity_type& get() const noexcept {
        return *source_;
    }

    friend bool operator==(entity_view left, entity_view right) {
        return detail::model_values_equal(left.get(), right.get());
    }

private:
    const entity_type* source_;
};

namespace detail {

template <typename source_type>
concept entity_source = any_entity<source_type> ||
    (requires { typename source_type::value_type; } && any_entity<typename source_type::value_type> && std::same_as<source_type, entity_rows<typename source_type::value_type>>);

template <typename source_type>
concept entity_span_source = is_model_span<source_type> && any_entity<typename source_type::value_type>;

template <typename source_type>
concept borrowable_entity_source = entity_source<source_type> || entity_span_source<source_type>;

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

[[nodiscard]] std::string_view validated_entity_json(std::string_view raw);

template <typename output_type>
void append_entity_null(output_type& output) {
    if constexpr (std::same_as<output_type, json_indexing_wire_sink>) {
        output.append_null();
    } else {
        output.append("null");
    }
}

template <typename output_type, typename value_type>
void append_entity_json(output_type& output, const value_type& value, bytes_encoding binary_encoding) {
    constexpr bool indexing = std::same_as<output_type, json_indexing_wire_sink>;
    if constexpr (any_entity<value_type>) {
        if constexpr (indexing) {
            output.begin_object();
        } else {
            output.push_back('{');
        }
        bool comma = false;
        const auto append_member = [&]<typename descriptor, std::size_t> {
            constexpr auto name = descriptor::name;
            if (!value.template is_set<name>()) {
                return;
            }
            if constexpr (indexing) {
                output.append_dynamic_member_key(comma, name.view());
            } else {
                if (comma) {
                    output.push_back(',');
                }
                append_json_string(output, name.view());
                output.push_back(':');
            }
            comma = true;
            if (value.template is_null<name>()) {
                append_entity_null(output);
                return;
            }
            const auto& member = value.template get<name>();
            using member_type = std::remove_cvref_t<decltype(member)>;
            if constexpr (is_raw_json_entity_column<descriptor>() && (std::same_as<member_type, std::string> || std::same_as<member_type, model_string>)) {
                if constexpr (indexing) {
                    auto token = json_token_storage::parse_borrowed(std::string_view(member), sizeof(json_value), {}, false, "invalid entity JSON", true);
                    if (!token) {
                        throw std::invalid_argument("entity JSON column does not contain valid JSON");
                    }
                    output.append_indexed_token(*token, json_node_kind::null);
                } else {
                    output.append(validated_entity_json(std::string_view(member)));
                }
            } else {
                append_entity_json(output, member, binary_encoding);
            }
        };
        for_each_descriptor<typename value_type::columns_type>(append_member);
        if constexpr (requires { typename value_type::relations_type; }) {
            for_each_descriptor<typename value_type::relations_type>(append_member);
        }
        if constexpr (indexing) {
            output.end_object();
        } else {
            output.push_back('}');
        }
    } else if constexpr (requires { value.rows(); }) {
        append_entity_json(output, value.rows(), binary_encoding);
    } else if constexpr (is_std_vector<value_type>::value || is_model_span<value_type>) {
        append_json_sequence(output, value, [&output, binary_encoding](const auto& item) {
            append_entity_json(output, item, binary_encoding);
        });
    } else if constexpr (is_optional<value_type>::value) {
        if (value) {
            append_entity_json(output, *value, binary_encoding);
        } else {
            append_entity_null(output);
        }
    } else if constexpr (std::same_as<value_type, model_bytes>) {
        if constexpr (std::same_as<output_type, std::string>) {
            append_model_binary(output, value.view(), binary_encoding);
        } else {
            output.append_binary(value.view(), binary_encoding);
        }
    } else {
        append_json_value(output, value);
    }
}

template <entity_source source_type>
struct model_output_traits<source_type> final : std::true_type {
    template <typename output_type>
    static void append(output_type& output, const source_type& source) {
        append_entity_json(output, source, bytes_encoding::base64);
    }

    // Compare the visible values, not allocation identity or persistence flags.
    [[nodiscard]] static bool equal(const source_type& left, const source_type& right) {
        if constexpr (any_entity<source_type>) {
            bool same = true;
            const auto compare = [&]<typename descriptor, std::size_t> {
                constexpr auto name = descriptor::name;
                same = same && left.template is_set<name>() == right.template is_set<name>() &&
                    left.template is_null<name>() == right.template is_null<name>() &&
                    (!left.template has_value<name>() || model_values_equal(left.template get<name>(), right.template get<name>()));
            };
            for_each_descriptor<typename source_type::columns_type>(compare);
            if constexpr (requires { typename source_type::relations_type; }) {
                for_each_descriptor<typename source_type::relations_type>(compare);
            }
            return same;
        } else {
            return model_values_equal(left.rows(), right.rows());
        }
    }
};

template <any_entity entity_type>
inline constexpr bool is_model_output_view<entity_view<entity_type>> = true;

template <any_entity entity_type>
struct model_output_traits<entity_view<entity_type>> final : std::true_type {
    template <typename output_type>
    static void append(output_type& output, entity_view<entity_type> view) {
        append_json_value(output, view.get());
    }
};

}  // namespace detail

// Default encoding uses the same model codec for roots and nested values.
template <detail::entity_source source_type>
void append_json(std::string& output, const source_type& source, bytes_encoding binary_encoding) {
    detail::append_entity_json(output, source, binary_encoding);
}

template <detail::entity_source source_type>
[[nodiscard]] std::string to_json(const source_type& source, bytes_encoding binary_encoding) {
    detail::json_wire_sink sink;
    detail::append_entity_json(sink, source, binary_encoding);
    return std::move(sink).finish();
}

namespace detail {

template <ruvia_model model_type, typename source_type>
[[nodiscard]] model_type map_entity(source_type&& source);

template <typename field_type, typename input_type>
[[nodiscard]] field_type convert_entity_to_model_value(input_type&& value) {
    using source_type = std::remove_cvref_t<input_type>;
    constexpr bool moving = !std::is_lvalue_reference_v<input_type>;
    if constexpr (is_model<field_type> && any_entity<source_type>) {
        return map_entity<field_type>(std::forward<input_type>(value));
    } else if constexpr (is_model_span<field_type>) {
        static_assert(!moving);
        if constexpr (field_type::extent != std::dynamic_extent) {
            if (value.size() != field_type::extent) {
                throw conversion_error(conversion_error::code_type::out_of_range, "entity array length does not match model span");
            }
        }
        return field_type(value);
    } else if constexpr (is_ruvia_array<field_type> || is_ruvia_boxed_array<field_type>) {
        using element_type = typename field_type::value_type;
        if constexpr (moving && is_ruvia_array<field_type> && std::same_as<source_type, std::vector<element_type>>) {
            return field_type(std::move(value));
        } else {
            field_type result;
            result.reserve(value.size());
            for (auto&& item : value) {
                if constexpr (std::same_as<source_type, std::vector<bool>>) {
                    model_value_factory::emplace_parsed(result, convert_entity_to_model_value<element_type>(static_cast<bool>(item)));
                } else if constexpr (moving) {
                    model_value_factory::emplace_parsed(result, convert_entity_to_model_value<element_type>(std::move(item)));
                } else {
                    model_value_factory::emplace_parsed(result, convert_entity_to_model_value<element_type>(item));
                }
            }
            return result;
        }
    } else if constexpr (is_ruvia_json_value<field_type> || is_ruvia_json_object<field_type>) {
        auto parsed = [&] {
            if constexpr (!moving) {
                return field_type::parse(std::string_view(value));
            } else if constexpr (std::same_as<source_type, model_string>) {
                return field_type::parse(std::move(value).take_string());
            } else {
                return field_type::parse(std::move(value));
            }
        }();
        if (!parsed) {
            throw conversion_error(conversion_error::code_type::invalid_format, is_ruvia_json_object<field_type> ? "entity JSON field is not a valid JSON object" : "entity JSON field is not valid JSON");
        }
        return std::move(*parsed);
    } else if constexpr (!moving && std::same_as<field_type, model_string>) {
        return model_string(std::string_view(value));
    } else if constexpr (!moving && std::same_as<field_type, model_bytes>) {
        return value.clone();
    } else if constexpr (is_model_scalar<field_type>) {
        try {
            return checked_model_scalar<field_type>(value);
        } catch (const std::out_of_range&) {
            throw conversion_error(conversion_error::code_type::out_of_range, "entity numeric value is out of range for model field");
        }
    } else if constexpr (is_chrono_timestamp<field_type> && is_chrono_timestamp<source_type>) {
        if (!timestamp_fits<field_type>(value)) {
            throw conversion_error(conversion_error::code_type::out_of_range, "entity timestamp value is out of range for model field");
        }
        return field_type(value);
    } else {
        return field_type(std::forward<input_type>(value));
    }
}

template <typename entity_type, fixed_string name>
consteval bool has_entity_member() {
    using columns = typename entity_type::columns_type;
    if constexpr (descriptor_index<columns, name>() < std::tuple_size_v<columns>) {
        return true;
    } else if constexpr (requires { typename entity_type::relations_type; }) {
        using relations = typename entity_type::relations_type;
        return descriptor_index<relations, name>() < std::tuple_size_v<relations>;
    }
    return false;
}

template <ruvia_model model_type, typename source_type>
[[nodiscard]] model_type map_entity(source_type&& source) {
    using entity_type = std::remove_cvref_t<source_type>;
    constexpr bool moving = !std::is_lvalue_reference_v<source_type>;
    static_assert(!moving || !json_model_codec<model_type>::borrows_storage);
    model_type result{};
    visit_model_fields(result, [&](const auto& descriptor, auto& slot) {
        constexpr auto name = std::remove_cvref_t<decltype(descriptor)>::source_name;
        if constexpr (has_entity_member<entity_type, name>()) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            using field_type = typename slot_type::value_type;
            if (!source.template is_set<name>()) {
                if constexpr (slot_type::field_options_type::has_default) {
                    slot.apply_default();
                }
                return;
            }
            if (source.template is_null<name>()) {
                if constexpr (slot_type::nullable) {
                    slot.set_null();
                    if constexpr (moving) {
                        source.template reset<name>();
                    }
                } else if constexpr (!slot_type::required) {
                    if constexpr (moving) {
                        source.template reset<name>();
                    }
                    if constexpr (slot_type::field_options_type::has_default) {
                        slot.apply_default();
                    }
                } else {
                    throw conversion_error(conversion_error::code_type::unexpected_null, "NULL entity member cannot map to non-nullable model field");
                }
                return;
            }
            if constexpr (moving) {
                slot.assign(convert_entity_to_model_value<field_type>(std::move(source).template take<name>()));
            } else {
                slot.assign(convert_entity_to_model_value<field_type>(source.template get<name>()));
            }
        }
    });
    return result;
}

// Stage conversions before touching the target.
// Only already converted, same-type values and explicit nulls reach the commit.
template <writable_entity entity_type, typename patch_type>
void patch_entity(entity_type& target, patch_type&& patch) {
    using columns_type = typename entity_type::columns_type;
    typename entity_storage_from_tuple<columns_type>::type staged;
    visit_model_fields(patch, [&](const auto& descriptor, const auto& slot) {
        constexpr auto name = std::remove_cvref_t<decltype(descriptor)>::source_name;
        constexpr auto index = descriptor_index<columns_type, name>();
        if constexpr (index < std::tuple_size_v<columns_type>) {
            using column_type = std::tuple_element_t<index, columns_type>;
            if constexpr (is_patchable_entity_column<column_type>()) {
                if (!slot.is_present()) {
                    return;
                }
                if (slot.is_null()) {
                    if constexpr (column_type::options.nullable_) {
                        staged.template set_null<name>();
                    } else {
                        throw std::invalid_argument("cannot patch non-nullable entity column with null");
                    }
                } else if (slot.has_value()) {
                    if constexpr (std::is_lvalue_reference_v<patch_type>) {
                        staged.template set<name>(slot.direct_value());
                    } else if constexpr (std::remove_cvref_t<decltype(slot)>::guaranteed_value) {
                        staged.template set<name>(std::move(patch).template take<name>());
                    } else {
                        staged.template set<name>(*std::move(patch).template take<name>());
                    }
                }
            }
        }
    });
    for_each_descriptor<columns_type>([&]<typename column_type, std::size_t> {
        constexpr auto name = column_type::name;
        if constexpr (is_patchable_entity_column<column_type>()) {
            if (staged.template has_value<name>()) {
                target.template set<name>(std::move(staged).template take<name>());
            } else if constexpr (column_type::options.nullable_) {
                if (staged.template is_null<name>()) {
                    target.template set_null<name>();
                }
            }
        }
    });
}

}  // namespace detail

// Only fields present in the parsed input express update intent. A default,
// initial value or manual assignment alone does not make a field present.
template <writable_entity entity_type, ruvia_model model_type>
    requires model_input_field<model_type>
void apply_model_patch(entity_type& target, const model_type& patch) {
    detail::patch_entity(target, patch);
}

template <writable_entity entity_type, ruvia_model model_type>
    requires(model_input_field<model_type> && std::same_as<model_type, std::remove_cvref_t<model_type>>)
void apply_model_patch(entity_type& target, model_type&& patch) {
    detail::patch_entity(target, std::move(patch));
}

template <ruvia_model model_type, any_entity entity_type>
    requires model_input_field<model_type>
[[nodiscard]] model_type from_entity(const entity_type& source) {
    return detail::map_entity<model_type>(source);
}

template <ruvia_model model_type, any_entity entity_type>
    requires model_input_field<model_type>
[[nodiscard]] model_type from_entity(entity_type&& source) {
    return detail::map_entity<model_type>(std::move(source));
}

// Only output types with borrowed fields depend on the source's lifetime.
template <ruvia_model model_type, any_entity entity_type>
    requires json_model_codec<model_type>::borrows_storage
[[nodiscard]] model_type from_entity_view(const entity_type& source RUVIA_LIFETIMEBOUND) {
    return detail::map_entity<model_type>(source);
}

template <ruvia_model model_type, any_entity entity_type>
    requires(!json_model_codec<model_type>::borrows_storage)
[[nodiscard]] model_type from_entity_view(const entity_type& source) {
    return detail::map_entity<model_type>(source);
}

template <ruvia_model model_type, any_entity entity_type>
model_type from_entity_view(const entity_type&&) = delete;

// Borrowed zero-copy projection view for immediate encoding (e.g. c.json(project_as<Out>(rows)))
// without std::move; rejected as a deferred handler return type via is_model_output_view.
template <ruvia_model model_type, detail::borrowable_entity_source source_type>
class entity_projection_view final {
    static constexpr bool span_source = detail::entity_span_source<source_type>;
    using storage_type = std::conditional_t<span_source, source_type, const source_type*>;

public:
    explicit entity_projection_view(const source_type& source RUVIA_LIFETIMEBOUND) noexcept
        requires(!span_source)
        :
        source_(std::addressof(source)) {}

    entity_projection_view(const source_type&&)
        requires(!span_source)
    = delete;

    explicit constexpr entity_projection_view(source_type source) noexcept
        requires span_source
        :
        source_(source) {}

    [[nodiscard]] decltype(auto) source() const noexcept {
        if constexpr (span_source) {
            return (source_);
        } else {
            return *source_;
        }
    }

    [[nodiscard]] bool empty() const noexcept
        requires(!any_entity<source_type>)
    {
        return source().empty();
    }

    [[nodiscard]] std::size_t size() const noexcept
        requires(!any_entity<source_type>)
    {
        return source().size();
    }

    friend bool operator==(entity_projection_view left, entity_projection_view right) {
        const auto equal = [](const auto& a, const auto& b) {
            return from_entity_view<model_type>(a) == from_entity_view<model_type>(b);
        };
        if constexpr (any_entity<source_type>) {
            return equal(left.source(), right.source());
        } else {
            const auto& lhs = left.source();
            const auto& rhs = right.source();
            return std::equal(lhs.begin(), lhs.end(), rhs.begin(), rhs.end(), equal);
        }
    }

private:
    storage_type source_;
};

// Only the owner travels through return values and coroutine frames. Build
// each short-lived view at its final address, immediately before encoding it.
template <ruvia_model model_type, detail::entity_source source_type>
class entity_projection final {
public:
    explicit entity_projection(source_type&& source) noexcept(std::is_nothrow_move_constructible_v<source_type>) :
        source_(std::move(source)) {}

    [[nodiscard]] const source_type& source() const& noexcept RUVIA_LIFETIMEBOUND {
        return source_;
    }
    const source_type& source() const&& = delete;

    [[nodiscard]] entity_projection clone() const {
        return entity_projection(source_.clone());
    }

    [[nodiscard]] bool empty() const noexcept
        requires(!any_entity<source_type>)
    {
        return source_.empty();
    }

    [[nodiscard]] std::size_t size() const noexcept
        requires(!any_entity<source_type>)
    {
        return source_.size();
    }

    friend bool operator==(const entity_projection& left, const entity_projection& right) {
        const auto equal = [](const auto& a, const auto& b) {
            return from_entity_view<model_type>(a) == from_entity_view<model_type>(b);
        };
        if constexpr (any_entity<source_type>) {
            return equal(left.source_, right.source_);
        } else {
            return std::equal(left.source_.begin(), left.source_.end(), right.source_.begin(), right.source_.end(), equal);
        }
    }

private:
    source_type source_;
};

template <ruvia_model model_type, detail::entity_source source_type>
[[nodiscard]] entity_projection_view<model_type, source_type> project_as(const source_type& source RUVIA_LIFETIMEBOUND) noexcept {
    return entity_projection_view<model_type, source_type>(source);
}

template <ruvia_model model_type, typename arg_type>
    requires(!std::is_lvalue_reference_v<arg_type> &&
        !std::is_const_v<std::remove_reference_t<arg_type>> &&
        detail::entity_source<std::remove_cvref_t<arg_type>>)
[[nodiscard]] entity_projection<model_type, std::remove_cvref_t<arg_type>> project_as(arg_type&& source) noexcept(std::is_nothrow_move_constructible_v<std::remove_cvref_t<arg_type>>) {
    return entity_projection<model_type, std::remove_cvref_t<arg_type>>(std::move(source));
}

template <ruvia_model model_type, detail::entity_source source_type>
void project_as(const source_type&&) = delete;

template <ruvia_model model_type, any_entity entity_type, std::size_t extent>
[[nodiscard]] constexpr entity_projection_view<model_type, std::span<const entity_type, extent>> project_as(std::span<const entity_type, extent> source) noexcept {
    return entity_projection_view<model_type, std::span<const entity_type, extent>>(source);
}

namespace detail {

template <ruvia_model model_type, borrowable_entity_source source_type>
inline constexpr bool is_model_output_view<entity_projection_view<model_type, source_type>> = true;

template <ruvia_model model_type, borrowable_entity_source source_type>
struct model_output_traits<entity_projection_view<model_type, source_type>> final : std::true_type {
    template <typename output_type>
    static void append(output_type& output, entity_projection_view<model_type, source_type> projection) {
        const auto write = [&output](const auto& row) {
            append_json_value(output, from_entity_view<model_type>(row));
        };
        if constexpr (any_entity<source_type>) {
            write(projection.source());
        } else {
            append_json_sequence(output, projection.source(), write);
        }
    }
};

template <ruvia_model model_type, entity_source source_type>
struct model_output_traits<entity_projection<model_type, source_type>> final : std::true_type {
    template <typename output_type>
    static void append(output_type& output, const entity_projection<model_type, source_type>& projection) {
        const auto write = [&output](const auto& row) {
            append_json_value(output, from_entity_view<model_type>(row));
        };
        if constexpr (any_entity<source_type>) {
            write(projection.source());
        } else {
            append_json_sequence(output, projection.source(), write);
        }
    }
};

}  // namespace detail

}  // namespace ruvia
