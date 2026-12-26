#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <algorithm>
#include <array>
#include <charconv>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/db_entity.h"
#include "ruvia/db_result.h"
#include "ruvia/entity_storage.h"
#include "ruvia/function_ref.h"
#include "ruvia/model_scalars.h"

namespace ruvia::detail {

// Both callbacks run synchronously. Element views borrow the input or scratch
// storage and are valid only for the duration of the visit.
void for_each_postgresql_array_element(std::string_view source, function_ref<void(std::optional<std::string_view>)> visit, function_ref<void(std::size_t)> reserve);

template <db_mapped_value t_type>
[[nodiscard]] t_type decode_array_element(std::string_view text) {
    if constexpr (is_optional<t_type>::value) {
        using v_type = typename is_optional<t_type>::value_type;
        return decode_array_element<v_type>(text);
    } else if constexpr (std::is_same_v<t_type, model_bytes>) {
        return unescape_postgresql_bytea(text);
    } else {
        return convert_text<t_type>(text);
    }
}

template <typename t_type>
    requires(db_mapped_value<t_type> || std::same_as<t_type, std::string_view>)
[[nodiscard]] t_type decode_non_null_field(const db_field& field) {
    if constexpr (is_optional<t_type>::value) {
        using value_type = typename is_optional<t_type>::value_type;
        return t_type(std::in_place, decode_non_null_field<value_type>(field));
    } else if constexpr (is_std_vector<t_type>::value) {
        using element_type = typename is_std_vector<t_type>::value_type;
        t_type result;
        const auto visit = [&result](std::optional<std::string_view> element) {
            if (element) {
                result.push_back(decode_array_element<element_type>(*element));
            } else if constexpr (is_optional<element_type>::value) {
                result.emplace_back(std::nullopt);
            } else {
                throw conversion_error(conversion_error::code_type::invalid_format, "NULL array element");
            }
        };
        const auto reserve = [&result](std::size_t count) {
            constexpr std::size_t initial_bytes = 64U * 1024U;
            result.reserve((std::min)(count, initial_bytes / sizeof(element_type)));
        };
        if (const auto text = field.raw_text()) {
            for_each_postgresql_array_element(*text, visit, reserve);
        } else {
            const auto owned = field.as<std::string>();
            for_each_postgresql_array_element(*owned, visit, reserve);
        }
        return result;
    } else {
        return *field.as<t_type>();
    }
}

template <typename e_type, typename c_type>
void decode_entity_field(e_type& entity, const db_field& field) {
    if (field.is_null()) {
        if constexpr (c_type::options.nullable_) {
            entity.template set_null<c_type::name>();
            return;
        } else {
            throw conversion_error(conversion_error::code_type::unexpected_null, "NULL in non-nullable database entity column");
        }
    }
    entity.template set<c_type::name>(decode_non_null_field<typename c_type::value_type>(field));
}

template <typename e_type>
class db_entity_row_decoder final {
    using columns_type = typename e_type::columns_type;
    static constexpr auto column_count = std::tuple_size_v<columns_type>;
    static constexpr auto missing_column = (std::numeric_limits<std::size_t>::max)();

public:
    db_entity_row_decoder() {
        selected_.fill(true);
    }

    explicit db_entity_row_decoder(const std::array<bool, column_count>& selected, bool wildcard = false) :
        selected_(selected),
        wildcard_(wildcard) {}

    void bind(std::span<const std::string> names) {
        bool ordered = names.size() == column_count;
        for_each_descriptor<columns_type>([&]<typename column_type, std::size_t i> {
            ordered = ordered && names[i] == column_type::name.view();
        });
        for_each_descriptor<columns_type>([&]<typename column_type, std::size_t i> {
            if (!selected_[i] && !wildcard_) {
                indices_[i] = missing_column;
                return;
            }
            if (ordered) {
                indices_[i] = i;
                return;
            }
            std::size_t match_index = missing_column;
            for (std::size_t j = 0; j < names.size(); ++j) {
                if (names[j] == column_type::name.view()) {
                    if (match_index != missing_column) {
                        throw conversion_error(conversion_error::code_type::invalid_format, "database result has ambiguous mapped column names");
                    }
                    match_index = j;
                }
            }
            if (selected_[i] && match_index == missing_column) {
                throw conversion_error(conversion_error::code_type::missing_column, "database result has no such column");
            }
            indices_[i] = match_index;
        });
        schema_ = names;
    }

    template <typename target_type>
    void decode_into(target_type& result, const db_row& row) const {
        for_each_descriptor<columns_type>([&]<typename column_type, std::size_t i> {
            if (indices_[i] != missing_column) {
                decode_entity_field<target_type, column_type>(result, row[indices_[i]]);
            }
        });
    }

    [[nodiscard]] e_type decode(const db_row& row) {
        const auto names = row.column_names();
        if (!schema_ || schema_->data() != names.data() || schema_->size() != names.size()) {
            bind(names);
        }
        e_type result;
        decode_into(result, row);
        result.clear_dirty();
        return result;
    }

private:
    std::array<bool, column_count> selected_{};
    std::array<std::size_t, column_count> indices_{};
    bool wildcard_{false};
    // Used only while synchronously mapping a live, immutable db_rows result.
    std::optional<std::span<const std::string>> schema_{};
};

inline void append_postgresql_array_quoted(std::string& output, std::string_view remaining) {
    output.push_back('"');
    while (!remaining.empty()) {
        const auto next_value = std::ranges::find_if(remaining, [](char ch) noexcept {
            return ch == '"' || ch == '\\' || ch == '\0';
        });
        if (next_value == remaining.end()) {
            output.append(remaining);
            break;
        }
        const auto special = static_cast<std::size_t>(next_value - remaining.begin());
        if (special != 0) {
            output.append(remaining.data(), special);
        }
        auto escaped_end = special;
        do {
            const char ch = remaining[escaped_end];
            if (ch == '\0') {
                throw std::invalid_argument("PostgreSQL array text cannot contain NUL");
            }
            output.push_back('\\');
            output.push_back(ch);
            ++escaped_end;
        } while (escaped_end < remaining.size() && (remaining[escaped_end] == '"' || remaining[escaped_end] == '\\' || remaining[escaped_end] == '\0'));
        remaining.remove_prefix(escaped_end);
    }
    output.push_back('"');
}

template <typename t_type>
void append_entity_array_value(std::string& output, const t_type& value) {
    if constexpr (is_optional<t_type>::value) {
        if (value) {
            append_entity_array_value(output, *value);
        } else {
            output += "NULL";
        }
    } else if constexpr (std::is_same_v<t_type, std::string> || std::is_same_v<t_type, model_string>) {
        append_postgresql_array_quoted(output, std::string_view(value));
    } else if constexpr (std::is_same_v<t_type, model_bytes>) {
        output += "\"\\\\x";
        append_lower_hex(output, value.view());
        output.push_back('"');
    } else if constexpr (std::is_same_v<t_type, uuid>) {
        output += value.to_string();
    } else if constexpr (std::is_same_v<t_type, decimal>) {
        value.append_to(output);
    } else if constexpr (is_civil_date<t_type>) {
        append_civil_date(output, value);
    } else if constexpr (is_chrono_timestamp<t_type>) {
        output.push_back('"');
        append_rfc3339(output, value);
        output.push_back('"');
    } else if constexpr (is_ruvia_enum<t_type>) {
        append_postgresql_array_quoted(output, require_enum_name(value));
    } else if constexpr (std::is_same_v<t_type, bool>) {
        output += value ? "t" : "f";
    } else if constexpr (std::is_floating_point_v<t_type>) {
        append_db_number(output, value);
    } else if constexpr (std::is_signed_v<t_type>) {
        append_db_number(output, static_cast<std::int64_t>(value));
    } else {
        append_db_number(output, static_cast<std::uint64_t>(value));
    }
}

template <typename t_type>
db_value entity_db_value(const t_type& value) {
    if constexpr (std::is_same_v<t_type, std::string> || std::is_same_v<t_type, model_string>) {
        return db_value(std::string_view(value));
    } else if constexpr (std::is_same_v<t_type, model_bytes>) {
        return db_value(value.view());
    } else if constexpr (std::is_same_v<t_type, bool> || is_model_integer<t_type> || std::is_floating_point_v<t_type> || std::is_same_v<t_type, uuid> || std::is_same_v<t_type, decimal> || is_civil_date<t_type> || is_chrono_timestamp<t_type> || is_ruvia_enum<t_type>) {
        return db_value(value);
    } else if constexpr (is_std_vector<t_type>::value) {
        std::string encoded;
        encoded.reserve(2U + value.size() * 4U);
        encoded.push_back('{');
        bool first = true;
        for (const auto& item : value) {
            if (!first) {
                encoded.push_back(',');
            }
            first = false;
            if constexpr (std::is_same_v<typename is_std_vector<t_type>::value_type, bool>) {
                append_entity_array_value(encoded, static_cast<bool>(item));
            } else {
                append_entity_array_value(encoded, item);
            }
        }
        encoded.push_back('}');
        return db_value_access::owned_string(std::move(encoded));
    } else {
        static_assert(std::is_same_v<t_type, void>, "unsupported entity value type");
    }
}

}  // namespace ruvia::detail

namespace ruvia {

template <typename projection_type, typename callback_type>
    requires detail::db_borrowed_visit<projection_type, callback_type>
void db_rows::for_each_borrowed(callback_type&& visit) const& {
    using view_type = db_projection_view<projection_type>;
    detail::db_entity_row_decoder<view_type> decoder;
    decoder.bind(column_names());
    for (const auto row : *this) {
        view_type view;
        decoder.decode_into(view.storage(), row);
        visit(std::as_const(view));
    }
}

// Decoding owns every text/array element independently of db_rows. SQL NULL
// requires an optional destination; malformed values keep conversion_error.
template <db_mapped_value value_type>
[[nodiscard]] value_type decode_db_field(const db_field& field) {
    if (field.is_null()) {
        if constexpr (detail::is_optional<value_type>::value) {
            return std::nullopt;
        } else {
            throw conversion_error(conversion_error::code_type::unexpected_null, "NULL in non-nullable entity column");
        }
    }
    return detail::decode_non_null_field<value_type>(field);
}

// A projection describes a subset of columns. Every declared column is required
// and must be unique in the result; unrelated result columns are ignored.
template <typename entity_type>
    requires(db_entity<entity_type> || db_projection<entity_type>)
[[nodiscard]] entity_type decode_db_row(const db_row& row) {
    detail::db_entity_row_decoder<entity_type> decoder;
    return decoder.decode(row);
}

template <typename entity_type>
    requires(db_entity<entity_type> || db_projection<entity_type>)
[[nodiscard]] entity_rows<entity_type> decode_db_rows(const db_rows& rows) {
    auto result = detail::db_result_access::make_entity_rows<entity_type>(rows.size());
    detail::db_entity_row_decoder<entity_type> decoder;
    for (const auto& row : rows) {
        result.push_back(decoder.decode(row));
    }
    return result;
}

template <typename entity_type>
    requires(db_entity<entity_type> || db_projection<entity_type>)
[[nodiscard]] entity_rows<entity_type> decode_db_rows(db_rows&& rows) {
    return decode_db_rows<entity_type>(std::as_const(rows));
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
