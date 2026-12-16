#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <array>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/decimal_text.h"
#include "ruvia/entity_storage.h"
#include "ruvia/fixed_string.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_scalars.h"
#include "ruvia/redis_value.h"

namespace ruvia {
class redis_predicate;
class redis_search_mapping;
}  // namespace ruvia

namespace ruvia::detail {

struct redis_mapping;

// Typed reply accessors that enforce the redis_value kind. A reply's type is
// chosen by the (untrusted) server, so a mismatch throws
// redis_error(protocol_error) rather than the raw accessors' std::logic_error,
// and an error reply throws redis_error(command_failed).
[[nodiscard]] std::string_view redis_value_string(const redis_value& value);
[[nodiscard]] std::string take_redis_string(redis_value&& value);
[[nodiscard]] std::span<const redis_value> redis_value_array(const redis_value& value);
[[nodiscard]] std::span<redis_value> redis_value_array(redis_value& value);
[[nodiscard]] std::vector<redis_value> take_redis_value_array(redis_value&& value);

// Redis hash fields support owning scalar values and one string/integer key.
// Character types are text units, not numbers, so they are not Redis numbers.
template <typename t_type>
inline constexpr bool is_redis_entity_native_integer = is_model_integer<std::remove_cvref_t<t_type>>;

template <typename t_type>
inline constexpr bool is_redis_entity_native_float = std::is_same_v<std::remove_cvref_t<t_type>, float> || std::is_same_v<std::remove_cvref_t<t_type>, double>;

template <typename t_type>
inline constexpr bool is_redis_entity_native_number = is_redis_entity_native_integer<t_type> || is_redis_entity_native_float<t_type>;

// The one classification of Redis column value types: entity validation,
// index validation, query compilation and writes all derive from it.
enum class redis_column_kind : std::uint8_t {
    unsupported,
    text,
    bool_,
    signed_value,
    unsigned_value,
    float32,
    float64,
};

template <typename t_type>
consteval redis_column_kind redis_number_kind() {
    if constexpr (std::is_same_v<t_type, float>) {
        return redis_column_kind::float32;
    } else if constexpr (std::is_same_v<t_type, double>) {
        return redis_column_kind::float64;
    } else if constexpr (std::is_signed_v<t_type>) {
        return redis_column_kind::signed_value;
    } else {
        return redis_column_kind::unsigned_value;
    }
}

template <typename t_type>
consteval redis_column_kind redis_column_value_kind() {
    using value_type = std::remove_cvref_t<t_type>;
    if constexpr (std::is_same_v<value_type, model_string> || std::is_same_v<value_type, std::string> || std::is_same_v<value_type, model_bytes> || std::is_same_v<value_type, uuid> || std::is_same_v<value_type, decimal> || is_civil_date<value_type> || is_chrono_timestamp<value_type> || is_ruvia_enum<value_type>) {
        return redis_column_kind::text;
    } else if constexpr (std::is_same_v<value_type, bool>) {
        return redis_column_kind::bool_;
    } else if constexpr (is_redis_entity_native_number<value_type>) {
        return redis_number_kind<value_type>();
    } else {
        return redis_column_kind::unsupported;
    }
}

template <typename t_type>
inline constexpr bool is_redis_entity_scalar = redis_column_value_kind<t_type>() != redis_column_kind::unsupported;

template <typename t_type>
inline constexpr bool is_redis_entity_primary_key_scalar =
    std::is_same_v<std::remove_cvref_t<t_type>, model_string> ||
    std::is_same_v<std::remove_cvref_t<t_type>, std::string> ||
    std::is_same_v<std::remove_cvref_t<t_type>, uuid> ||
    is_ruvia_enum<t_type> ||
    redis_column_value_kind<t_type>() == redis_column_kind::signed_value ||
    redis_column_value_kind<t_type>() == redis_column_kind::unsigned_value;

[[noreturn]] inline void throw_invalid_redis_scalar(std::string_view message) {
    throw redis_error(backend_error_code::protocol_error, message);
}

inline constexpr std::size_t redis_scalar_scratch_size = 128;
using redis_scalar_scratch_type = std::array<char, redis_scalar_scratch_size>;

template <typename t_type>
[[nodiscard]] std::string_view encode_redis_number(t_type value, std::span<char, redis_scalar_scratch_size> scratch) {
    if constexpr (std::is_floating_point_v<t_type>) {
        if (!std::isfinite(value)) {
            throw_invalid_redis_scalar("non-finite Redis scalar");
        }
        const auto result_value = std::to_chars(scratch.data(), scratch.data() + scratch.size(), value, std::chars_format::general, std::numeric_limits<t_type>::max_digits10);
        if (result_value.ec != std::errc{}) {
            throw_invalid_redis_scalar("failed to encode Redis scalar");
        }
        return {scratch.data(), static_cast<std::size_t>(result_value.ptr - scratch.data())};
    } else {
        return format_decimal(std::span<char, max_decimal_size>(scratch.data(), max_decimal_size), value);
    }
}

template <typename t_type>
[[nodiscard]] std::string_view encode_redis_scalar(const t_type& value, std::span<char, redis_scalar_scratch_size> scratch) {
    using scalar_type = std::remove_cvref_t<t_type>;
    if constexpr (std::is_same_v<scalar_type, model_string>) {
        return value.view();
    } else if constexpr (std::is_same_v<scalar_type, std::string> || std::is_same_v<scalar_type, std::string_view>) {
        return value;
    } else if constexpr (std::is_same_v<scalar_type, model_bytes>) {
        return as_chars(value.view());
    } else if constexpr (is_ruvia_enum<scalar_type>) {
        return require_enum_name(value);
    } else if constexpr (std::is_same_v<scalar_type, uuid>) {
        return value.format_to(std::span<char, uuid::text_size>(scratch.data(), uuid::text_size));
    } else if constexpr (std::is_same_v<scalar_type, decimal>) {
        static_assert(redis_scalar_scratch_size >= decimal::max_text_size);
        return value.format_to(std::span<char, decimal::max_text_size>(scratch.data(), decimal::max_text_size));
    } else if constexpr (is_civil_date<scalar_type>) {
        static_assert(redis_scalar_scratch_size >= civil_date_wire_size);
        format_model_civil_date(value, std::span<char, civil_date_wire_size>(scratch.data(), civil_date_wire_size));
        return {scratch.data(), civil_date_wire_size};
    } else if constexpr (is_chrono_timestamp<scalar_type>) {
        static_assert(redis_scalar_scratch_size >= rfc3339_utc_max_size);
        return format_model_timestamp(value, std::span<char, rfc3339_utc_max_size>(scratch.data(), rfc3339_utc_max_size));
    } else if constexpr (std::is_same_v<scalar_type, bool>) {
        return value ? std::string_view("1") : std::string_view("0");
    } else if constexpr (is_redis_entity_native_number<scalar_type>) {
        return encode_redis_number(value, scratch);
    } else {
        static_assert(always_false<scalar_type>, "unsupported Redis scalar type");
    }
}

template <typename t_type>
[[nodiscard]] t_type decode_redis_scalar(std::string_view value) {
    using scalar_type = std::remove_cvref_t<t_type>;
    if constexpr (std::is_same_v<scalar_type, model_string>) {
        model_string result_value;
        result_value.assign(value);
        return result_value;
    } else if constexpr (std::is_same_v<scalar_type, std::string>) {
        return std::string(value.data(), value.size());
    } else if constexpr (std::is_same_v<scalar_type, model_bytes>) {
        return model_bytes(as_bytes(value));
    } else if constexpr (std::is_same_v<scalar_type, bool>) {
        if (value == "0") {
            return false;
        }
        if (value == "1") {
            return true;
        }
        throw conversion_error(conversion_error::code_type::invalid_format, "malformed Redis boolean scalar");
    } else if constexpr (is_redis_entity_native_number<scalar_type> || std::is_same_v<scalar_type, uuid> || std::is_same_v<scalar_type, decimal> || is_civil_date<scalar_type> || is_chrono_timestamp<scalar_type> || is_ruvia_enum<scalar_type>) {
        return convert_text<scalar_type>(value);
    } else {
        static_assert(always_false<scalar_type>, "unsupported Redis scalar type");
    }
}

template <typename t_type>
[[nodiscard]] t_type decode_redis_scalar(std::string&& value) {
    using scalar_type = std::remove_cvref_t<t_type>;
    if constexpr (std::is_same_v<scalar_type, model_string>) {
        model_string result_value;
        result_value.assign(std::move(value));
        return result_value;
    } else if constexpr (std::is_same_v<scalar_type, std::string>) {
        return std::move(value);
    } else {
        return decode_redis_scalar<t_type>(std::string_view(value));
    }
}

// The storage prefix already includes its delimiter; id remains binary-safe.
[[nodiscard]] inline std::string redis_entity_key(std::string_view storage_prefix, std::string_view id) {
    if (id.empty()) {
        throw std::invalid_argument("Redis entity ID must not be empty");
    }
    std::string key;
    key.reserve(storage_prefix.size() + id.size());
    key.append(storage_prefix);
    key.append(id);
    return key;
}

template <typename entity_type>
[[nodiscard]] std::optional<std::string_view> try_redis_entity_id(const entity_type& entity, std::span<char, redis_scalar_scratch_size> scratch) {
    std::optional<std::string_view> id;
    for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t> {
        if constexpr (column_type::options.primary_key_) {
            if (entity.template is_set<column_type::name>() && !entity.template is_null<column_type::name>()) {
                const auto encoded = encode_redis_scalar(entity.template get<column_type::name>(), scratch);
                if (!encoded.empty()) {
                    id = encoded;
                }
            }
        }
    });
    return id;
}

template <typename entity_type>
[[nodiscard]] std::string_view redis_entity_id(const entity_type& entity, std::span<char, redis_scalar_scratch_size> scratch) {
    const auto id = try_redis_entity_id(entity, scratch);
    if (!id) {
        throw std::invalid_argument("Redis entity requires an ID");
    }
    return *id;
}

enum class redis_predicate_op : std::uint8_t { equal,
    not_equal,
    less,
    less_equal,
    greater,
    greater_equal,
    logical_and,
    logical_or,
    logical_not,
    between,
    in,
    not_in,
    matches,
    contains,
    starts_with };
enum class redis_literal_kind : std::uint8_t { null,
    string,
    signed_integer,
    unsigned_integer,
    real,
    boolean };

// Literals own their text immediately. Only Redis scalar values are accepted;
// SQL expressions, statements and backend parameter types cannot enter this AST.
class redis_literal final {
    using storage_type = std::variant<std::monostate, std::string, std::int64_t, std::uint64_t, double, bool>;

public:
    redis_literal() noexcept = default;
    explicit redis_literal(std::nullptr_t) noexcept;
    explicit redis_literal(std::string_view value);
    explicit redis_literal(const char* value);
    template <typename value_type>
        requires std::is_same_v<value_type, bool>
    explicit redis_literal(value_type value) :
        storage_(value) {}
    template <typename value_type>
        requires is_model_integer<value_type>
    explicit redis_literal(value_type value) {
        if constexpr (std::is_signed_v<value_type>) {
            storage_.emplace<std::int64_t>(value);
        } else {
            storage_.emplace<std::uint64_t>(value);
        }
    }
    template <typename value_type>
        requires std::is_floating_point_v<value_type>
    explicit redis_literal(value_type value) :
        storage_(checked_model_float<double>(value)) {}
    explicit redis_literal(const model_string& value);
    explicit redis_literal(const model_bytes& value);
    explicit redis_literal(byte_view value);
    explicit redis_literal(const uuid& value);
    explicit redis_literal(const decimal& value);
    explicit redis_literal(civil_date value);
    template <typename timestamp_type>
        requires is_chrono_timestamp<timestamp_type>
    explicit redis_literal(timestamp_type value) {
        std::string rendered;
        rendered.reserve(30);
        append_rfc3339(rendered, value);
        storage_.emplace<std::string>(std::move(rendered));
    }
    template <typename enum_type>
        requires is_ruvia_enum<enum_type>
    explicit redis_literal(enum_type value) :
        redis_literal(require_enum_name(value)) {}
    redis_literal(redis_literal&&) noexcept = default;
    redis_literal& operator=(redis_literal&&) = delete;
    redis_literal(const redis_literal&) = default;
    redis_literal& operator=(const redis_literal&) = delete;

    [[nodiscard]] redis_literal_kind kind() const noexcept;
    [[nodiscard]] std::string_view text() const& noexcept RUVIA_LIFETIMEBOUND;
    std::string_view text() const&& = delete;
    [[nodiscard]] std::int64_t signed_value() const noexcept;
    [[nodiscard]] std::uint64_t unsigned_value() const noexcept;
    [[nodiscard]] double real_value() const noexcept;
    [[nodiscard]] bool boolean_value() const noexcept;

private:
    storage_type storage_;
};

}  // namespace ruvia::detail

namespace ruvia {

template <typename value_type>
concept redis_predicate_argument = requires(value_type&& value) { detail::redis_literal(std::forward<value_type>(value)); };

}  // namespace ruvia

namespace ruvia::detail {
using ::ruvia::redis_predicate_argument;

// Postorder: a leaf owns its scalar or contiguous BETWEEN/IN operands. A
// logical operator follows its operands and records the right subtree's size,
// so concatenating trees never requires rebasing indices.
struct redis_predicate_node final {
    redis_predicate_op operation_;
    std::variant<redis_literal, std::vector<redis_literal>, std::size_t> operand_;
    std::string_view field_{};
    std::string_view entity_prefix_{};
};

// What the RediSearch compiler needs to know about one entity column.
struct redis_column_info final {
    std::string_view name_;
    redis_column_kind kind_{redis_column_kind::unsupported};
    bool primary_key_{false};
};

// The per-entity column table every compiler entry point consumes.
template <typename entity_type>
inline constexpr auto redis_query_columns = [] {
    std::array<redis_column_info, std::tuple_size_v<typename entity_type::columns_type>> columns{};
    for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t i> {
        columns[i] = {column_type::name.view(), redis_column_value_kind<typename column_type::value_type>(), column_type::options.primary_key_};
    });
    return columns;
}();

template <typename entity_type>
inline constexpr std::size_t redis_primary_key_index = [] {
    const auto& columns = redis_query_columns<entity_type>;
    std::size_t index = 0;
    while (!columns[index].primary_key_) {
        ++index;
    }
    return index;
}();

template <typename entity_type>
using redis_primary_key_column = std::tuple_element_t<redis_primary_key_index<entity_type>, typename entity_type::columns_type>;

// The canonical ID when the predicate is exactly `primary key == literal`.
[[nodiscard]] std::optional<std::string_view> redis_primary_key(const redis_mapping& mapping, const redis_predicate& predicate, std::span<char, redis_scalar_scratch_size> scratch);

[[nodiscard]] inline std::optional<std::string_view> extract_redis_entity_id_from_key(std::string_view storage_prefix, std::string_view key) noexcept {
    if (key.size() <= storage_prefix.size() || !key.starts_with(storage_prefix)) {
        return std::nullopt;
    }
    return key.substr(storage_prefix.size());
}

template <typename entity_type>
using redis_projection_mask = std::array<std::uint8_t, redis_query_columns<entity_type>.size()>;

template <typename field_type, typename entity_type>
void decode_redis_entity_field(entity_type& entity, redis_value* value, std::string_view expected_id) {
    if (value == nullptr || value->is_null()) {
        if constexpr (field_type::options.nullable_) {
            entity.template set_null<field_type::name>();
            return;
        }
        throw redis_error(backend_error_code::protocol_error, "required entity field missing from hash");
    }
    using column_value_type = std::remove_cvref_t<typename field_type::value_type>;
    if constexpr (std::is_same_v<column_value_type, model_string> || std::is_same_v<column_value_type, std::string>) {
        entity.template set<field_type::name>(decode_redis_scalar<column_value_type>(take_redis_string(std::move(*value))));
    } else {
        entity.template set<field_type::name>(decode_redis_scalar<column_value_type>(redis_value_string(*value)));
    }
    if constexpr (field_type::options.primary_key_) {
        redis_scalar_scratch_type scratch;
        const auto id = encode_redis_scalar(entity.template get<field_type::name>(), scratch);
        if (id.empty()) {
            throw redis_error(backend_error_code::protocol_error, "invalid stored entity ID");
        }
        if (id != expected_id) {
            throw redis_error(backend_error_code::protocol_error, "entity ID does not match its Redis key");
        }
    }
}

template <typename entity_type>
entity_type decode_redis_entity_entries(
    auto&& visit_entries,
    std::string_view key,
    std::string_view storage_prefix,
    const std::optional<redis_projection_mask<entity_type>>& projected_mask) {
    constexpr std::size_t col_count = std::tuple_size_v<typename entity_type::columns_type>;
    std::array<redis_value*, col_count> value_slots{};
    visit_entries([&](std::string_view name, redis_value& value) {
        bool matched = false;
        for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t index> {
            if (!matched && name == field_type::name.view()) {
                if (value_slots[index] != nullptr) {
                    throw redis_error(backend_error_code::protocol_error, "duplicate entity field");
                }
                value_slots[index] = &value;
                matched = true;
            }
        });
    });

    const auto expected_id = extract_redis_entity_id_from_key(storage_prefix, key);
    if (!expected_id) {
        throw redis_error(backend_error_code::protocol_error, "entity Redis key does not match repository prefix");
    }

    entity_type entity;
    for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t index> {
        if (!projected_mask || (*projected_mask)[index]) {
            decode_redis_entity_field<field_type>(entity, value_slots[index], *expected_id);
        }
    });
    entity.clear_dirty();
    return entity;
}

template <typename entity_type>
entity_type decode_redis_entity(
    std::span<redis_value> fields_value,
    std::string_view key,
    std::string_view storage_prefix,
    const std::optional<redis_projection_mask<entity_type>>& projected_mask = std::nullopt) {
    if (fields_value.size() % 2 != 0) {
        throw redis_error(backend_error_code::protocol_error, "invalid entity hash reply");
    }
    return decode_redis_entity_entries<entity_type>(
        [&](auto&& accept) {
        for (std::size_t i = 0; i < fields_value.size(); i += 2) {
            accept(redis_value_string(fields_value[i]), fields_value[i + 1]);
        }
    },
        key,
        storage_prefix,
        projected_mask);
}

template <typename entity_type>
entity_type decode_redis_entity(
    redis_value& reply,
    std::string_view key,
    std::string_view storage_prefix,
    const std::optional<redis_projection_mask<entity_type>>& projected_mask = std::nullopt) {
    if (reply.is_map()) {
        auto entries = std::move(reply).take_map();
        return decode_redis_entity_entries<entity_type>(
            [&](auto&& accept) {
            for (auto& entry : entries) {
                accept(redis_value_string(entry.key_), entry.value_);
            }
        },
            key,
            storage_prefix,
            projected_mask);
    }
    return decode_redis_entity<entity_type>(redis_value_array(reply), key, storage_prefix, projected_mask);
}

}  // namespace ruvia::detail

namespace ruvia {

template <typename entity_type, fixed_string name>
class redis_field_reference;

// An owning Redis filter. Literal text is copied into standard strings when
// the filter is built, so the filter may outlive the strings used to build it.
// Compilation produces a command that owns every argument independently.
// NUMERIC indexes compare doubles. Float operands widen exactly before
// encoding, like indexed float fields; double operands are never rounded to
// float. Cast explicitly when float rounding is intended.
class redis_predicate final {
public:
    redis_predicate() noexcept = default;
    redis_predicate(const redis_predicate& other);
    redis_predicate& operator=(const redis_predicate& other);
    redis_predicate(redis_predicate&&) noexcept = default;
    redis_predicate& operator=(redis_predicate&&) noexcept = default;
    ~redis_predicate() = default;
    [[nodiscard]] bool empty() const noexcept;
    redis_predicate& and_where(const redis_predicate& other) & RUVIA_LIFETIMEBOUND;
    redis_predicate&& and_where(const redis_predicate& other) && RUVIA_LIFETIMEBOUND;
    redis_predicate& or_where(const redis_predicate& other) & RUVIA_LIFETIMEBOUND;
    redis_predicate&& or_where(const redis_predicate& other) && RUVIA_LIFETIMEBOUND;
    friend redis_predicate operator&&(redis_predicate left, const redis_predicate& right);
    friend redis_predicate operator||(redis_predicate left, const redis_predicate& right);
    [[nodiscard]] redis_predicate operator!() const;

private:
    template <typename, fixed_string>
    friend class redis_field_reference;
    friend class redis_search_mapping;
    friend std::optional<std::string_view> detail::redis_primary_key(const detail::redis_mapping&, const redis_predicate&, std::span<char, detail::redis_scalar_scratch_size>);

    explicit redis_predicate(detail::redis_predicate_node node);
    redis_predicate& combine(detail::redis_predicate_op operation, const redis_predicate& other);
    void append(detail::redis_predicate_op operation, const redis_predicate& right);
    std::vector<detail::redis_predicate_node> nodes_;
};

struct redis_column_options final {
    bool primary_key_{false};
    bool nullable_{false};
};

template <fixed_string field_name, typename t_type, redis_column_options options_type = {}>
struct redis_column final {
    static_assert(detail::is_redis_entity_scalar<t_type>, "Redis columns require owning scalar values");
    static_assert(!options_type.primary_key_ || (detail::is_redis_entity_primary_key_scalar<t_type> && !options_type.nullable_), "Redis primary keys must be non-nullable strings or integers");
    static constexpr auto name = field_name;
    using value_type = t_type;
    static constexpr auto options = options_type;
};

namespace detail {
template <typename t_type>
struct is_redis_column : std::false_type {};
template <fixed_string name, typename t_type, redis_column_options options_type>
struct is_redis_column<redis_column<name, t_type, options_type>> : std::true_type {};

template <typename columns>
inline constexpr bool redis_columns = all_tuple_members<columns, is_redis_column>();

}  // namespace detail

template <typename entity>
concept redis_entity = requires {
    typename entity::redis_entity_type;
    typename entity::columns_type;
    requires std::same_as<entity, typename entity::redis_entity_type>;
    requires detail::redis_columns<typename entity::columns_type>;
    { entity::key_prefix() } -> std::convertible_to<std::string_view>;
};

// Created only by redis_field_reference::asc() / desc().
class redis_order_term final {
public:
    [[nodiscard]] std::string_view column() const noexcept {
        return column_;
    }
    [[nodiscard]] order_direction direction() const noexcept {
        return direction_;
    }

private:
    template <typename, fixed_string>
    friend class redis_field_reference;

    constexpr redis_order_term(std::string_view column, order_direction direction) noexcept :
        column_(column),
        direction_(direction) {}

    std::string_view column_;
    order_direction direction_;
};

template <typename entity_type, fixed_string name>
class redis_field_reference final {
    static_assert(redis_entity<entity_type>, "Redis field references require a Redis entity");
    static_assert(entity_type::template column_index<name>() < std::tuple_size_v<typename entity_type::columns_type>);
    using column_descriptor_type = std::tuple_element_t<entity_type::template column_index<name>(), typename entity_type::columns_type>;
    using column_value_type = std::remove_cvref_t<typename column_descriptor_type::value_type>;
    using in_value_type = detail::entity_in_value_type<column_value_type>;
    using operation = detail::redis_predicate_op;

public:
    template <redis_predicate_argument value_type>
    [[nodiscard]] redis_predicate operator==(value_type&& value) const {
        return compare(operation::equal, std::forward<value_type>(value));
    }
    template <redis_predicate_argument value_type>
    [[nodiscard]] redis_predicate operator!=(value_type&& value) const {
        return compare(operation::not_equal, std::forward<value_type>(value));
    }
    template <redis_predicate_argument value_type>
    [[nodiscard]] redis_predicate operator<(value_type&& value) const {
        return compare(operation::less, std::forward<value_type>(value));
    }
    template <redis_predicate_argument value_type>
    [[nodiscard]] redis_predicate operator<=(value_type&& value) const {
        return compare(operation::less_equal, std::forward<value_type>(value));
    }
    template <redis_predicate_argument value_type>
    [[nodiscard]] redis_predicate operator>(value_type&& value) const {
        return compare(operation::greater, std::forward<value_type>(value));
    }
    template <redis_predicate_argument value_type>
    [[nodiscard]] redis_predicate operator>=(value_type&& value) const {
        return compare(operation::greater_equal, std::forward<value_type>(value));
    }
    [[nodiscard]] redis_predicate is_null() const {
        return compare(operation::equal, nullptr);
    }
    [[nodiscard]] redis_predicate is_not_null() const {
        return compare(operation::not_equal, nullptr);
    }
    template <redis_predicate_argument lower_type, redis_predicate_argument upper_type>
    [[nodiscard]] redis_predicate between(lower_type&& lower, upper_type&& upper) const {
        std::vector<detail::redis_literal> bounds;
        bounds.reserve(2);
        bounds.emplace_back(std::forward<lower_type>(lower));
        bounds.emplace_back(std::forward<upper_type>(upper));
        return redis_predicate({operation::between, std::move(bounds), name.view(), entity_type::key_prefix()});
    }
    [[nodiscard]] redis_predicate in(argument_list<in_value_type> values) const {
        return list(values.span(), operation::in);
    }
    template <typename elem_type>
        requires(std::same_as<elem_type, bool> && !std::same_as<in_value_type, bool>)
    [[nodiscard]] redis_predicate in(std::initializer_list<elem_type> values) const {
        return list(std::span<const bool>(values.begin(), values.size()), operation::in);
    }
    template <std::ranges::contiguous_range range_type>
        requires(
            std::ranges::sized_range<range_type> &&
            !std::constructible_from<argument_list<in_value_type>, range_type&&> &&
            redis_predicate_argument<const std::ranges::range_value_t<range_type>&>)
    [[nodiscard]] redis_predicate in(range_type&& values) const {
        using element_type = std::remove_cvref_t<std::ranges::range_value_t<range_type>>;
        return list(std::span<const element_type>(std::ranges::data(values), std::ranges::size(values)), operation::in);
    }
    [[nodiscard]] redis_predicate not_in(argument_list<in_value_type> values) const {
        return list(values.span(), operation::not_in);
    }
    template <typename elem_type>
        requires(std::same_as<elem_type, bool> && !std::same_as<in_value_type, bool>)
    [[nodiscard]] redis_predicate not_in(std::initializer_list<elem_type> values) const {
        return list(std::span<const bool>(values.begin(), values.size()), operation::not_in);
    }
    template <std::ranges::contiguous_range range_type>
        requires(
            std::ranges::sized_range<range_type> &&
            !std::constructible_from<argument_list<in_value_type>, range_type&&> &&
            redis_predicate_argument<const std::ranges::range_value_t<range_type>&>)
    [[nodiscard]] redis_predicate not_in(range_type&& values) const {
        using element_type = std::remove_cvref_t<std::ranges::range_value_t<range_type>>;
        return list(std::span<const element_type>(std::ranges::data(values), std::ranges::size(values)), operation::not_in);
    }
    // RediSearch TEXT full-text query helpers (for fields indexed with redis_index_kind::text).
    [[nodiscard]] redis_predicate matches(std::string_view query) const {
        return compare(operation::matches, query);
    }
    [[nodiscard]] redis_predicate contains(std::string_view term) const {
        return compare(operation::contains, term);
    }
    [[nodiscard]] redis_predicate starts_with(std::string_view prefix) const {
        return compare(operation::starts_with, prefix);
    }
    [[nodiscard]] redis_order_term asc() const noexcept {
        return redis_order_term(name.view(), order_direction::asc);
    }
    [[nodiscard]] redis_order_term desc() const noexcept {
        return redis_order_term(name.view(), order_direction::desc);
    }

private:
    template <detail::redis_predicate_argument value_type>
    static redis_predicate compare(operation op, value_type&& value) {
        return redis_predicate({op, detail::redis_literal(std::forward<value_type>(value)), name.view(), entity_type::key_prefix()});
    }
    template <typename value_type>
    static redis_predicate list(std::span<const value_type> values, operation op) {
        std::vector<detail::redis_literal> items;
        items.reserve(values.size());
        for (const auto& value : values) {
            items.emplace_back(value);
        }
        return redis_predicate({op, std::move(items), name.view(), entity_type::key_prefix()});
    }
};

#define RUVIA_REDIS_COLUMN(name, value_type, ...) ::ruvia::redis_column<::ruvia::fixed_string{#name}, value_type __VA_OPT__(, ) __VA_ARGS__>

// Zero-overhead CRTP host of a Redis entity: `struct session final :
// redis_entity_base<session, "session", columns...> {};` satisfies redis_entity.
// set<field>() 检查整数范围与有限浮点溢出；整数列不隐式接受浮点输入。
// 失败保留原值和 unset/null 状态；经显式转换执行的赋值由调用方负责。
template <typename derived_type, fixed_string prefix, typename... columns>
class redis_entity_base : public entity_owner<derived_type, entity_value_storage<columns...>> {
    static_assert((detail::is_redis_column<columns>::value && ...), "Redis entities require RUVIA_REDIS_COLUMN descriptors");
    static_assert((std::size_t{columns::options.primary_key_} + ... + std::size_t{0}) == 1, "Redis entities require exactly one primary key");

public:
    using redis_entity_type = derived_type;

    static constexpr std::string_view key_prefix() noexcept {
        return prefix.view();
    }
    template <fixed_string field_name>
    static constexpr redis_field_reference<derived_type, field_name> column() noexcept {
        return {};
    }
};

#define RUVIA_REDIS_ENTITY(name, entity_prefix, ...) \
    struct name final : ::ruvia::redis_entity_base<name, ::ruvia::fixed_string{entity_prefix} __VA_OPT__(, ) __VA_ARGS__> {}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
