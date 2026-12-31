#pragma once

#if defined(RUVIA_ENABLE_DATABASE) || defined(RUVIA_ENABLE_REDIS)

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/byte_view.h"
#include "ruvia/checked_integer.h"
#include "ruvia/decimal_text.h"
#include "ruvia/fixed_string.h"
#include "ruvia/model_scalars.h"

namespace ruvia {

// Failure category shared by db_error and redis_error.
enum class backend_error_code : std::uint8_t {
    not_configured = 1,
    // DNS resolution, TCP/TLS establishment, or the startup handshake
    // (authentication, database selection) failed.
    connect_failed,
    io_error,
    protocol_error,
    // The server rejected one statement or command.
    command_failed,
    timeout,
    cancelled,
    closing,
};

// Interruptions use generic codes so every asynchronous API shares the same
// standard conditions; backend-specific failures retain their own category.
[[nodiscard]] std::error_code make_error_code(backend_error_code code) noexcept;

// Sort direction of one ordering key, shared by the SQL and Redis query layers.
enum class order_direction : std::uint8_t {
    asc,
    desc,
};

// Field option marking a primary-key field on SQL or Redis RUVIA_MODEL entities.
struct field_primary_key final {
    using ruvia_model_option_marker_type = void;
};

#define RUVIA_PK ::ruvia::field_primary_key

// A database field or Redis reply that cannot become the requested type.
class conversion_error final : public std::runtime_error {
public:
    enum class code_type : std::uint8_t {
        invalid_format,
        out_of_range,
        unexpected_null,
        missing_column,
        unexpected_row_count,
    };

    conversion_error(code_type code, std::string_view message) :
        std::runtime_error(std::string(message)),
        code_(code) {}

    [[nodiscard]] code_type code() const noexcept {
        return code_;
    }

private:
    code_type code_;
};

}  // namespace ruvia

template <>
struct std::is_error_code_enum<ruvia::backend_error_code> : std::true_type {};

namespace ruvia::detail {

enum class text_scalar_parse_error : std::uint8_t {
    invalid_format,
    out_of_range,
};

[[nodiscard]] std::optional<civil_date> try_parse_db_calendar_date(std::string_view text, std::size_t year_size, bool before_common_era) noexcept;
[[nodiscard]] std::optional<utc_microseconds> try_parse_db_timestamp_utc(std::string_view text) noexcept;

template <typename duration_type>
[[nodiscard]] std::optional<std::chrono::sys_time<duration_type>> try_parse_db_timestamp(std::string_view text) noexcept {
    if (const auto parsed = try_parse_db_timestamp_utc(text)) {
        return std::chrono::floor<duration_type>(*parsed);
    }
    return std::nullopt;
}

struct query_row_count_policy final {
    static constexpr std::uint64_t default_value = 0;
    static constexpr bool implicit_conversion = true;
    static constexpr const char* invalid_value_message = "query row count must be in 0..9223372036854775807";

    template <std::integral integer_type>
    [[nodiscard]] static constexpr bool is_valid_value(integer_type value) noexcept {
        return std::cmp_greater_equal(+value, 0) && std::in_range<std::int64_t>(+value);
    }
};

}  // namespace ruvia::detail

namespace ruvia {

template <typename t_type>
concept text_scalar = std::is_same_v<t_type, std::remove_cv_t<t_type>> &&
    (std::is_same_v<t_type, bool> ||
        standard_integer<t_type> ||
        std::is_floating_point_v<t_type> ||
        std::is_same_v<t_type, std::string> ||
        std::is_same_v<t_type, std::string_view> ||
        std::is_same_v<t_type, std::vector<std::byte>> ||
        std::is_same_v<t_type, uuid> ||
        std::is_same_v<t_type, decimal> ||
        std::is_same_v<t_type, civil_date> ||
        std::is_same_v<t_type, utc_seconds> ||
        std::is_same_v<t_type, utc_milliseconds> ||
        std::is_same_v<t_type, utc_microseconds> ||
        enum_model<t_type>);

// Non-negative row count or offset in SQL and RediSearch 64-bit signed range.
// Checked before narrowing so negative integers cannot wrap into huge counts.
class query_row_count final : public checked_integer<query_row_count, std::uint64_t, detail::query_row_count_policy> {
public:
    using checked_integer::checked_integer;
};

static_assert(std::is_trivially_copyable_v<query_row_count>);
static_assert(sizeof(query_row_count) == sizeof(std::uint64_t));

}  // namespace ruvia

namespace ruvia::detail {

using ::ruvia::text_scalar;

// The one text-to-scalar syntax shared by database results and Redis replies:
// boolean tokens 1/t/true/TRUE and 0/f/false/FALSE, strict decimal integers
// (std::from_chars: no whitespace or '+'), finite floating-point values,
// RFC 9562 UUIDs, exact decimals, ISO 8601 / SQL dates & timestamps, and
// RUVIA_ENUM wire names. std::string_view borrows `text`. A number that is
// syntactically complete but not representable is out_of_range; any other
// rejection, including a non-finite value, is invalid_format.
template <text_scalar t_type>
[[nodiscard]] tl::expected<t_type, text_scalar_parse_error> parse_text_scalar(std::string_view text) {
    using result_type = tl::expected<t_type, text_scalar_parse_error>;
    if constexpr (std::is_same_v<t_type, std::string_view>) {
        return result_type(tl::in_place, text);
    } else if constexpr (std::is_same_v<t_type, std::string>) {
        return result_type(tl::in_place, text);
    } else if constexpr (std::is_same_v<t_type, std::vector<std::byte>>) {
        const auto bytes = as_bytes(text);
        return result_type(tl::in_place, bytes.begin(), bytes.end());
    } else if constexpr (std::is_same_v<t_type, uuid>) {
        if (const auto parsed = uuid::try_parse(text)) {
            return result_type(tl::in_place, *parsed);
        }
        return tl::unexpected(text_scalar_parse_error::invalid_format);
    } else if constexpr (std::is_same_v<t_type, decimal>) {
        bool out_of_range;
        if (const auto parsed = decimal_parse_access::parse(text, out_of_range)) {
            return result_type(tl::in_place, *parsed);
        }
        return tl::unexpected(out_of_range ? text_scalar_parse_error::out_of_range : text_scalar_parse_error::invalid_format);
    } else if constexpr (is_civil_date<t_type>) {
        // PostgreSQL's ISO DATE spells the first supported civil year as 0001 BC.
        const auto parsed = text.size() == 13 && text.starts_with("0001-") && text.ends_with(" BC")
            ? try_parse_db_calendar_date(text, 4, true)
            : try_parse_civil_date(text);
        if (parsed) {
            return result_type(tl::in_place, *parsed);
        }
        return tl::unexpected(text_scalar_parse_error::invalid_format);
    } else if constexpr (is_chrono_timestamp<t_type>) {
        if (const auto parsed = try_parse_db_timestamp<typename t_type::duration>(text)) {
            return result_type(tl::in_place, *parsed);
        }
        return tl::unexpected(text_scalar_parse_error::invalid_format);
    } else if constexpr (is_ruvia_enum<t_type>) {
        if (const auto parsed = try_parse_enum<t_type>(text)) {
            return result_type(tl::in_place, *parsed);
        }
        return tl::unexpected(text_scalar_parse_error::invalid_format);
    } else if constexpr (std::is_same_v<t_type, bool>) {
        if (const auto parsed = parse_request_bool(text)) {
            return result_type(tl::in_place, *parsed);
        }
        if (text == "t" || text == "TRUE") {
            return result_type(tl::in_place, true);
        }
        if (text == "f" || text == "FALSE") {
            return result_type(tl::in_place, false);
        }
        return tl::unexpected(text_scalar_parse_error::invalid_format);
    } else {
        t_type converted{};
        if (const auto error = parse_decimal_value(text, converted); error != std::errc{}) {
            return tl::unexpected(error == std::errc::result_out_of_range ? text_scalar_parse_error::out_of_range : text_scalar_parse_error::invalid_format);
        }
        return result_type(tl::in_place, converted);
    }
}

// The one text-to-scalar conversion for database fields and Redis replies.
template <text_scalar t_type>
[[nodiscard]] conversion_error make_text_scalar_conversion_error(text_scalar_parse_error error) {
    if constexpr (std::is_same_v<t_type, bool>) {
        return conversion_error(conversion_error::code_type::invalid_format, "text is not a boolean");
    } else if constexpr (std::is_same_v<t_type, uuid>) {
        return conversion_error(conversion_error::code_type::invalid_format, "text is not a valid UUID");
    } else if constexpr (std::is_same_v<t_type, decimal>) {
        return conversion_error(error == text_scalar_parse_error::out_of_range ? conversion_error::code_type::out_of_range : conversion_error::code_type::invalid_format, "text is not a valid decimal");
    } else if constexpr (is_civil_date<t_type> || is_chrono_timestamp<t_type>) {
        return conversion_error(conversion_error::code_type::invalid_format, "text is not a valid date or timestamp");
    } else if constexpr (is_ruvia_enum<t_type>) {
        return conversion_error(conversion_error::code_type::invalid_format, "text is not a valid enum value");
    } else {
        return conversion_error(error == text_scalar_parse_error::out_of_range ? conversion_error::code_type::out_of_range : conversion_error::code_type::invalid_format, "text is not a valid number");
    }
}

template <text_scalar t_type>
[[nodiscard]] tl::expected<t_type, conversion_error> try_convert_text(std::string_view text) {
    auto parsed = parse_text_scalar<t_type>(text);
    if (!parsed) {
        return tl::unexpected(make_text_scalar_conversion_error<t_type>(parsed.error()));
    }
    return tl::expected<t_type, conversion_error>(tl::in_place, std::move(*parsed));
}

template <text_scalar t_type>
[[nodiscard]] t_type convert_text(std::string_view text) {
    auto parsed = try_convert_text<t_type>(text);
    if (!parsed) {
        throw parsed.error();
    }
    return std::move(*parsed);
}

// Position of the descriptor named `name` in a descriptor tuple (entity
// columns or relations), or the tuple size when it is absent.
template <typename tuple_type, fixed_string name>
consteval std::size_t descriptor_index() {
    return []<std::size_t... i>(std::index_sequence<i...>) consteval {
        const std::array<std::string_view, sizeof...(i)> names{std::tuple_element_t<i, tuple_type>::name.view()...};
        return fixed_name_index(names, name.view());
    }(std::make_index_sequence<std::tuple_size_v<tuple_type>>{});
}

// Visits every element of a descriptor tuple (entity columns, relations, join
// columns) in declaration order as function.template operator()<element, index>().
template <typename tuple_type, typename function_type>
constexpr void for_each_descriptor(function_type&& function) {
    [&]<std::size_t... i>(std::index_sequence<i...>) {
        (function.template operator()<std::tuple_element_t<i, tuple_type>, i>(), ...);
    }(std::make_index_sequence<std::tuple_size_v<tuple_type>>{});
}

template <typename target_type, typename tuple_type>
struct tuple_contains final : std::false_type {};

template <typename target_type, typename... element_types>
struct tuple_contains<target_type, std::tuple<element_types...>> final : std::bool_constant<(std::same_as<target_type, element_types> || ... || false)> {};

template <typename target_type, typename tuple_type>
inline constexpr bool tuple_contains_v = tuple_contains<target_type, tuple_type>::value;

template <typename value_type>
using entity_in_value_type = std::conditional_t<
    std::same_as<value_type, std::string>,
    std::string_view,
    std::conditional_t<std::same_as<value_type, std::vector<std::byte>>, byte_view, value_type>>;

}  // namespace ruvia::detail

#endif  // defined(RUVIA_ENABLE_DATABASE) || defined(RUVIA_ENABLE_REDIS)
