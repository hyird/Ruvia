#pragma once

#ifdef RUVIA_ENABLE_REDIS

#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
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
#include "ruvia/model_value.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
#include "ruvia/redis_executor.h"
#include "ruvia/task.h"

namespace ruvia {
enum class redis_index_kind : std::uint8_t;
class redis_predicate;
struct redis_find_options;
struct redis_write_options;
struct redis_repository_config;
class redis_write_result;
}  // namespace ruvia

namespace ruvia::detail {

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
    if constexpr (std::is_same_v<value_type, string> || std::is_same_v<value_type, std::string> || std::is_same_v<value_type, bytes> || std::is_same_v<value_type, uuid> || std::is_same_v<value_type, decimal> || is_civil_date<value_type> || is_chrono_timestamp<value_type> || is_ruvia_enum<value_type>) {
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
    std::is_same_v<std::remove_cvref_t<t_type>, string> ||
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
    if constexpr (std::is_same_v<scalar_type, string>) {
        return value.view();
    } else if constexpr (std::is_same_v<scalar_type, std::string> || std::is_same_v<scalar_type, std::string_view>) {
        return value;
    } else if constexpr (std::is_same_v<scalar_type, bytes>) {
        return as_chars(value.view());
    } else if constexpr (is_ruvia_enum<scalar_type>) {
        return require_enum_name(value);
    } else if constexpr (std::is_same_v<scalar_type, uuid>) {
        return value.format_to(std::span<char, uuid::text_size>(scratch.data(), uuid::text_size));
    } else if constexpr (std::is_same_v<scalar_type, decimal>) {
        std::string rendered = value.to_string();
        if (rendered.size() > scratch.size()) {
            throw_invalid_redis_scalar("decimal Redis scalar exceeds scratch size");
        }
        rendered.copy(scratch.data(), rendered.size());
        return {scratch.data(), rendered.size()};
    } else if constexpr (is_civil_date<scalar_type>) {
        std::string rendered;
        rendered.reserve(16);
        append_civil_date(rendered, value);
        rendered.copy(scratch.data(), rendered.size());
        return {scratch.data(), rendered.size()};
    } else if constexpr (is_chrono_timestamp<scalar_type>) {
        std::string rendered;
        rendered.reserve(32);
        append_rfc3339(rendered, value);
        rendered.copy(scratch.data(), rendered.size());
        return {scratch.data(), rendered.size()};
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
    if constexpr (std::is_same_v<scalar_type, string>) {
        string result_value;
        result_value.assign(value);
        return result_value;
    } else if constexpr (std::is_same_v<scalar_type, std::string>) {
        return std::string(value.data(), value.size());
    } else if constexpr (std::is_same_v<scalar_type, bytes>) {
        return bytes(as_bytes(value));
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
    if constexpr (std::is_same_v<scalar_type, string>) {
        string result_value;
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

[[nodiscard]] inline bool redis_entity_key_matches(std::string_view storage_prefix, std::string_view id, std::string_view key) noexcept {
    return !id.empty() && key.size() == storage_prefix.size() + id.size() && key.starts_with(storage_prefix) && key.substr(storage_prefix.size()) == id;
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

enum class redis_binary_operator : std::uint8_t { equal,
    not_equal,
    less,
    less_equal,
    greater,
    greater_equal,
    logical_and,
    logical_or,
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
    explicit redis_literal(const string& value);
    explicit redis_literal(const bytes& value);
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

struct redis_predicate_node final {
    enum class kind_type : std::uint8_t { field,
        literal,
        binary,
        between,
        list,
        logical_not };

    explicit redis_predicate_node(kind_type kind) noexcept;
    explicit redis_predicate_node(redis_literal&& value) noexcept;
    redis_predicate_node(const redis_predicate_node& other, std::size_t offset = 0);
    redis_predicate_node(redis_predicate_node&&) noexcept = default;
    redis_predicate_node& operator=(redis_predicate_node&&) = delete;
    redis_predicate_node& operator=(const redis_predicate_node&) = delete;
    kind_type kind_;
    redis_binary_operator binary_{redis_binary_operator::equal};
    std::string_view field_{};
    std::string_view entity_prefix_{};
    redis_literal literal_;
    std::vector<std::size_t> operands_;
};

struct redis_predicate_storage final {
    explicit redis_predicate_storage(std::size_t initial_capacity = 0);
    redis_predicate_storage(const redis_predicate_storage&) = default;
    std::vector<redis_predicate_node> nodes_;
    std::size_t root_{};
    std::size_t add(redis_predicate_node::kind_type kind);
    template <redis_predicate_argument value_type>
    std::size_t add_value(value_type&& value) {
        redis_literal literal(std::forward<value_type>(value));
        nodes_.emplace_back(std::move(literal));
        return nodes_.size() - 1;
    }
};

[[nodiscard]] const redis_script& redis_orm_write_script();
[[nodiscard]] const redis_script& redis_orm_delete_script();

// Keep writes through the default (unindexed) mapping searchable too.
[[nodiscard]] constexpr bool redis_has_tag_shadow(redis_column_kind kind) noexcept {
    return kind == redis_column_kind::text || kind == redis_column_kind::bool_;
}

class redis_orm_write_builder final {
public:
    redis_orm_write_builder(std::string_view storage_prefix, std::string_view id, std::string_view mode, redis_write_options options, std::size_t required_count, std::size_t mutation_arguments);
    void append_arg(std::string_view value);
    void append_field(std::string_view field, std::optional<std::string_view> value, redis_column_kind column_kind, bool numeric_index);
    [[nodiscard]] redis_encoded_script_call finish() &&;

private:
    redis_encoded_script_call call_;
    std::size_t remaining_args_{0};
};

[[nodiscard]] redis_encoded_script_call make_redis_orm_delete_call(std::string_view storage_prefix, std::string_view id);
[[nodiscard]] redis_write_result redis_orm_exec_result(redis_value&& reply);
[[nodiscard]] redis_write_result redis_orm_delete_result(redis_value&& reply);
void redis_orm_status_result(redis_value&& reply);
[[nodiscard]] std::uint64_t redis_orm_count(const redis_value& reply);
[[nodiscard]] std::uint64_t redis_orm_count_result(redis_value&& reply);
[[nodiscard]] bool redis_orm_exists_result(redis_value&& reply);

// What the RediSearch compiler needs to know about one entity column.
struct redis_column_info final {
    std::string_view name_;
    redis_column_kind kind_{redis_column_kind::unsupported};
    bool primary_key_{false};
};

// The per-entity column table every compiler entry point below consumes.
template <typename entity_type>
inline constexpr auto redis_query_columns = [] {
    std::array<redis_column_info, std::tuple_size_v<typename entity_type::columns_type>> columns{};
    for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t i> {
        columns[i] = {column_type::name.view(), redis_column_value_kind<typename column_type::value_type>(), column_type::options.primary_key_};
    });
    return columns;
}();

struct redis_index_definition final {
    std::string column_;
    redis_index_kind kind_{};
    bool sortable_{false};
};

// A repository's validated storage and index layout. Only
// normalize_redis_mapping builds one, so every index column exists, is a safe
// identifier outside the reserved __ruvia_ namespace, is unique, and has an
// index kind that fits its value kind. `columns_` views the entity's static
// schema; `prefix_` is the redis_entity_base key prefix that binds predicates and
// names the index `<prefix_>:idx`; `storage_prefix_` is the escaped prefix plus ':'.
// `column_index_kinds_[i]` is the index kind of `columns_[i]` (none when the
// column is not indexed).
struct redis_mapping final {
    std::span<const redis_column_info> columns_;
    std::string prefix_;
    std::string storage_prefix_;
    std::vector<redis_index_definition> indexes_;
    std::vector<redis_index_kind> column_index_kinds_;

    [[nodiscard]] redis_index_kind index_kind(std::string_view column) const noexcept;
    [[nodiscard]] bool sortable(std::string_view column) const noexcept;
};

// `columns` must be the entity's static descriptor table.
[[nodiscard]] redis_mapping normalize_redis_mapping(std::span<const redis_column_info> columns, std::string_view prefix, const redis_repository_config& config);

// The canonical ID when the predicate is exactly `primary key == literal`.
[[nodiscard]] std::optional<std::string_view> redis_primary_key(const redis_mapping& mapping, const redis_predicate& predicate, std::span<char, redis_scalar_scratch_size> scratch);

[[nodiscard]] inline std::optional<std::string_view> extract_redis_entity_id_from_key(std::string_view storage_prefix, std::string_view key) noexcept {
    if (key.size() <= storage_prefix.size() || !key.starts_with(storage_prefix)) {
        return std::nullopt;
    }
    return key.substr(storage_prefix.size());
}

template <typename entity_type>
using redis_projection_mask = std::array<bool, std::tuple_size_v<typename entity_type::columns_type>>;

template <typename entity_type>
[[nodiscard]] bool redis_projection_includes_pk(const redis_projection_mask<entity_type>& mask) noexcept {
    bool included = false;
    for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t index> {
        if constexpr (field_type::options.primary_key_) {
            included = mask[index];
        }
    });
    return included;
}

template <typename entity_type, typename item_type>
[[nodiscard]] std::optional<redis_projection_mask<entity_type>> build_redis_projection_mask(std::span<const item_type> fields) {
    if (fields.empty()) {
        return std::nullopt;
    }
    redis_projection_mask<entity_type> mask{};
    for (const auto& field : fields) {
        std::string_view name;
        if constexpr (std::same_as<item_type, borrowed_text>) {
            name = field.view();
        } else {
            name = field;
        }
        if (name.empty()) {
            throw std::invalid_argument("Redis projection field name must not be empty");
        }
        bool matched = false;
        for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t index> {
            if (!matched && name == field_type::name.view()) {
                if (mask[index]) {
                    throw std::invalid_argument("duplicate Redis projection field");
                }
                mask[index] = true;
                matched = true;
            }
        });
        if (!matched) {
            throw std::invalid_argument("unknown Redis projection field");
        }
    }
    return mask;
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

    if (!extract_redis_entity_id_from_key(storage_prefix, key).has_value()) {
        throw redis_error(backend_error_code::protocol_error, "entity Redis key does not match repository prefix");
    }

    entity_type entity;
    for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t index> {
        if (projected_mask.has_value() && !(*projected_mask)[index]) {
            // Leave unselected columns unloaded (`unset`).
            return;
        }
        if (value_slots[index] != nullptr && !value_slots[index]->is_null()) {
            using column_value_type = std::remove_cvref_t<typename field_type::value_type>;
            auto& raw_value = *value_slots[index];
            if constexpr (std::is_same_v<column_value_type, string> || std::is_same_v<column_value_type, std::string>) {
                entity.template set<field_type::name>(decode_redis_scalar<column_value_type>(take_redis_string(std::move(raw_value))));
            } else {
                entity.template set<field_type::name>(decode_redis_scalar<column_value_type>(redis_value_string(raw_value)));
            }
        } else if constexpr (field_type::options.nullable_) {
            entity.template set_null<field_type::name>();
        } else {
            throw redis_error(backend_error_code::protocol_error, "required entity field missing from hash");
        }
    });

    redis_scalar_scratch_type id_scratch;
    if (const auto id = try_redis_entity_id(entity, id_scratch)) {
        if (!redis_entity_key_matches(storage_prefix, *id, key)) {
            throw redis_error(backend_error_code::protocol_error, "entity ID does not match its Redis key");
        }
    } else if (!projected_mask.has_value() || redis_projection_includes_pk<entity_type>(*projected_mask)) {
        throw redis_error(backend_error_code::protocol_error, "invalid stored entity ID");
    }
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

template <typename entity_type>
struct redis_map_one final {
    std::string key_;
    std::size_t storage_prefix_size_{0};
    std::optional<entity_type> operator()(redis_value&& reply) const {
        const std::string_view storage_prefix(key_.data(), storage_prefix_size_);
        if (reply.is_map()) {
            if (reply.map().empty()) {
                return std::nullopt;
            }
            return decode_redis_entity<entity_type>(reply, key_, storage_prefix);
        }
        auto fields_value = take_redis_value_array(std::move(reply));
        if (fields_value.empty()) {
            return std::nullopt;
        }
        return decode_redis_entity<entity_type>(std::span<redis_value>(fields_value), key_, storage_prefix);
    }
};

template <typename entity_type>
struct redis_map_hmget final {
    std::string key_;
    std::size_t storage_prefix_size_{0};
    redis_projection_mask<entity_type> projected_mask_{};
    std::vector<std::string> requested_fields_;
    bool pk_appended_{false};

    std::optional<entity_type> operator()(redis_value&& reply) const {
        auto values = take_redis_value_array(std::move(reply));
        if (values.size() != requested_fields_.size()) {
            throw redis_error(backend_error_code::protocol_error, "invalid HMGET reply count for entity");
        }
        const std::string_view storage_prefix(key_.data(), storage_prefix_size_);
        const auto expected_id = extract_redis_entity_id_from_key(storage_prefix, key_);
        if (!expected_id) {
            throw redis_error(backend_error_code::protocol_error, "entity Redis key does not match repository prefix");
        }

        const std::size_t selected_count = pk_appended_ ? requested_fields_.size() - 1U : requested_fields_.size();
        if (pk_appended_) {
            const auto& pk_val = values.back();
            if (pk_val.is_null()) {
                return std::nullopt;
            }
            if (redis_value_string(pk_val) != *expected_id) {
                throw redis_error(backend_error_code::protocol_error, "entity ID does not match its Redis key");
            }
        } else {
            bool pk_present = false;
            for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t> {
                if constexpr (field_type::options.primary_key_) {
                    for (std::size_t i = 0; i < selected_count; ++i) {
                        if (requested_fields_[i] == field_type::name.view()) {
                            pk_present = !values[i].is_null();
                            break;
                        }
                    }
                }
            });
            if (!pk_present) {
                return std::nullopt;
            }
        }

        constexpr std::size_t col_count = std::tuple_size_v<typename entity_type::columns_type>;
        std::array<redis_value*, col_count> value_slots{};
        for (std::size_t i = 0; i < selected_count; ++i) {
            bool matched = false;
            for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t index> {
                if (!matched && requested_fields_[i] == field_type::name.view()) {
                    value_slots[index] = &values[i];
                    matched = true;
                }
            });
        }

        std::optional<entity_type> result(std::in_place);
        auto& entity = *result;
        for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t index> {
            if (!projected_mask_[index]) {
                return;
            }
            if (value_slots[index] != nullptr && !value_slots[index]->is_null()) {
                using column_value_type = std::remove_cvref_t<typename field_type::value_type>;
                auto& raw_value = *value_slots[index];
                if constexpr (std::is_same_v<column_value_type, string> || std::is_same_v<column_value_type, std::string>) {
                    entity.template set<field_type::name>(decode_redis_scalar<column_value_type>(take_redis_string(std::move(raw_value))));
                } else {
                    entity.template set<field_type::name>(decode_redis_scalar<column_value_type>(redis_value_string(raw_value)));
                }
            } else if constexpr (field_type::options.nullable_) {
                entity.template set_null<field_type::name>();
            } else {
                throw redis_error(backend_error_code::protocol_error, "required entity field missing from hash");
            }
        });

        redis_scalar_scratch_type id_scratch;
        if (const auto id = try_redis_entity_id(entity, id_scratch)) {
            if (!redis_entity_key_matches(storage_prefix, *id, key_)) {
                throw redis_error(backend_error_code::protocol_error, "entity ID does not match its Redis key");
            }
        } else if (redis_projection_includes_pk<entity_type>(projected_mask_)) {
            throw redis_error(backend_error_code::protocol_error, "invalid stored entity ID");
        }
        entity.clear_dirty();
        return result;
    }
};

template <typename entity_type>
struct redis_map_search final {
    std::string storage_prefix_;  // The cold search can outlive the borrowed mapping.
    std::optional<redis_projection_mask<entity_type>> projected_mask_{};

    std::pair<entity_rows<entity_type>, std::uint64_t> decode_resp2(std::span<redis_value> values) const {
        if (values.empty() || values.size() % 2 != 1) {
            throw redis_error(backend_error_code::protocol_error, "invalid entity search reply");
        }
        const auto count = redis_orm_count(values.front());
        const auto documents = (values.size() - 1) / 2;
        if (count < documents) {
            throw redis_error(backend_error_code::protocol_error, "invalid entity search count");
        }
        entity_rows<entity_type> rows;
        rows.reserve(documents);
        for (std::size_t i = 1; i < values.size(); i += 2) {
            const auto key = redis_value_string(values[i]);
            // A document may expire between index matching and field loading.
            if (values[i + 1].is_null()) {
                continue;
            }
            rows.push_back(decode_redis_entity<entity_type>(values[i + 1], key, storage_prefix_, projected_mask_));
        }
        return {std::move(rows), count};
    }

    std::pair<entity_rows<entity_type>, std::uint64_t> decode_resp3(redis_value& reply) const {
        std::optional<std::uint64_t> total;
        redis_value* results_node = nullptr;
        auto entries = std::move(reply).take_map();
        for (auto& entry : entries) {
            const auto key = redis_value_string(entry.key_);
            if (key == "total_results") {
                total = redis_orm_count(entry.value_);
            } else if (key == "results") {
                results_node = &entry.value_;
            }
        }
        if (!total.has_value() || results_node == nullptr) {
            throw redis_error(backend_error_code::protocol_error, "invalid RESP3 entity search reply");
        }
        const auto doc_values = redis_value_array(*results_node);
        entity_rows<entity_type> rows;
        rows.reserve(doc_values.size());
        for (auto& doc_node : doc_values) {
            if (!doc_node.is_map()) {
                throw redis_error(backend_error_code::protocol_error, "invalid RESP3 search document entry");
            }
            std::optional<std::string> doc_key;
            redis_value* extra_attrs = nullptr;
            auto doc_entries = std::move(doc_node).take_map();
            for (auto& kv : doc_entries) {
                const auto attr_name = redis_value_string(kv.key_);
                if (attr_name == "id") {
                    doc_key = take_redis_string(std::move(kv.value_));
                } else if (attr_name == "extra_attributes") {
                    extra_attrs = &kv.value_;
                }
            }
            if (!doc_key.has_value()) {
                throw redis_error(backend_error_code::protocol_error, "missing document key in RESP3 search reply");
            }
            if (extra_attrs != nullptr && extra_attrs->is_null()) {
                continue;
            }
            if (extra_attrs == nullptr) {
                rows.push_back(decode_redis_entity<entity_type>(std::span<redis_value>{}, *doc_key, storage_prefix_, projected_mask_));
                continue;
            }
            rows.push_back(decode_redis_entity<entity_type>(*extra_attrs, *doc_key, storage_prefix_, projected_mask_));
        }
        return {std::move(rows), *total};
    }

    std::pair<entity_rows<entity_type>, std::uint64_t> operator()(redis_value&& reply) const {
        if (reply.is_map()) {
            return decode_resp3(reply);
        }
        auto values = take_redis_value_array(std::move(reply));
        return decode_resp2(std::span<redis_value>(values));
    }
};

template <typename entity_type>
struct redis_map_many final {
    redis_map_search<entity_type> search_;
    entity_rows<entity_type> operator()(redis_value&& reply) const {
        return std::move(search_(std::move(reply)).first);
    }
};

template <typename entity_type>
struct redis_map_first final {
    redis_map_search<entity_type> search_;
    std::optional<entity_type> operator()(redis_value&& reply) const {
        auto result_value = search_(std::move(reply));
        if (result_value.first.empty()) {
            return std::nullopt;
        }
        if (result_value.first.size() != 1) {
            throw redis_error(backend_error_code::protocol_error, "multiple entities in find_first reply");
        }
        return std::move(result_value.first[0]);
    }
};

}  // namespace ruvia::detail

namespace ruvia {

template <typename entity_type, fixed_string name>
class redis_field_reference;

namespace detail {
struct redis_predicate_access;
}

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
    friend struct detail::redis_predicate_access;
    static redis_predicate create(std::size_t initial_capacity = 0);
    redis_predicate& combine(detail::redis_binary_operator operation, const redis_predicate& other);
    void append(detail::redis_binary_operator operation, const redis_predicate& right);
    std::unique_ptr<detail::redis_predicate_storage> storage_;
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
inline constexpr bool redis_columns = []<std::size_t... indices>(std::index_sequence<indices...>) {
    return (is_redis_column<std::tuple_element_t<indices, columns>>::value && ...);
}(std::make_index_sequence<std::tuple_size_v<columns>>{});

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
    using in_value_type = std::conditional_t<
        std::is_same_v<column_value_type, std::string> || std::is_same_v<column_value_type, string>,
        std::string_view,
        std::conditional_t<std::is_same_v<column_value_type, bytes>, byte_view, column_value_type>>;
    using operation = detail::redis_binary_operator;
    using kind = detail::redis_predicate_node::kind_type;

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
        auto result_value = create_field(4);
        auto& storage = *result_value.storage_;
        const auto lower_node = storage.add_value(std::forward<lower_type>(lower));
        const auto upper_node = storage.add_value(std::forward<upper_type>(upper));
        storage.root_ = storage.add(kind::between);
        storage.nodes_[storage.root_].operands_ = {0, lower_node, upper_node};
        return result_value;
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
    static redis_predicate create_field(std::size_t initial_capacity) {
        auto result_value = redis_predicate::create(initial_capacity);
        auto& storage = *result_value.storage_;
        const auto index = storage.add(kind::field);
        storage.nodes_[index].field_ = name.view();
        storage.nodes_[index].entity_prefix_ = entity_type::key_prefix();
        return result_value;
    }
    template <detail::redis_predicate_argument value_type>
    static redis_predicate compare(operation op, value_type&& value) {
        auto result_value = create_field(3);
        auto& storage = *result_value.storage_;
        const auto literal = storage.add_value(std::forward<value_type>(value));
        storage.root_ = storage.add(kind::binary);
        storage.nodes_[storage.root_].binary_ = op;
        storage.nodes_[storage.root_].operands_ = {0, literal};
        return result_value;
    }
    template <typename value_type>
    static redis_predicate list(std::span<const value_type> values, operation op) {
        auto result_value = create_field(values.size() + 3);
        auto& storage = *result_value.storage_;
        std::vector<std::size_t> operands;
        operands.reserve(values.size());
        for (const auto& value : values) {
            operands.push_back(storage.add_value(value));
        }
        const auto list_node = storage.add(kind::list);
        storage.nodes_[list_node].operands_ = std::move(operands);
        storage.root_ = storage.add(kind::binary);
        storage.nodes_[storage.root_].binary_ = op;
        storage.nodes_[storage.root_].operands_ = {0, list_node};
        return result_value;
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
    struct name final : ::ruvia::redis_entity_base<name, ::ruvia::fixed_string{entity_prefix}, __VA_ARGS__> {}

// FT.SEARCH always returns one page (`LIMIT offset num`, default `0 10`):
// https://redis.io/docs/latest/commands/ft.search/
// With `limit_` unset, find() and find_and_count() return the first
// redis_find_default_limit matches after `offset_`; page with offset_ / limit_.
inline constexpr std::uint64_t redis_find_default_limit = 100;

// Redis filters, projection and pagination.
struct redis_find_options final {
    redis_predicate where_{};
    std::optional<redis_order_term> order_{};
    std::optional<query_row_count> offset_{};
    std::optional<query_row_count> limit_{};
    borrowed_span<borrowed_text> select_{};
};

enum class redis_index_kind : std::uint8_t {
    none,
    tag,
    text,
    numeric,
};

struct redis_index_config final {
    borrowed_text column_{};
    redis_index_kind kind_{redis_index_kind::tag};
    bool sortable_{false};
};

// RediSearch index settings. The key prefix comes only from redis_entity_base.
struct redis_repository_config final {
    std::vector<redis_index_config> indexes_{};
};

enum class redis_search_mode : std::uint8_t {
    rows,
    first,
    count,
};

// Validated, owning schema configuration; no connection or worker is required.
// Entities live in hashes `<escaped-prefix>:<id>` indexed by `<prefix>:idx`.
// Build one per entity at startup and pass it to redis_executor::repository(mapping).
class redis_search_mapping final {
public:
    // Each index column must be a unique, identifier-named entity column whose
    // type fits the index kind; violations throw std::invalid_argument.
    template <typename entity_type>
        requires redis_entity<entity_type>
    [[nodiscard]] static redis_search_mapping create(const redis_repository_config& config = {}) {
        return redis_search_mapping(detail::normalize_redis_mapping(detail::redis_query_columns<entity_type>, entity_type::key_prefix(), config));
    }

    redis_search_mapping(const redis_search_mapping& other);
    redis_search_mapping(redis_search_mapping&&) noexcept = default;
    redis_search_mapping& operator=(const redis_search_mapping& other);
    redis_search_mapping& operator=(redis_search_mapping&& other) noexcept;

    // rows uses limit_ or redis_find_default_limit; first caps that page at one.
    // count validates all options but counts all matches, ignoring pagination.
    // Commands own all arguments independently of this mapping.
    [[nodiscard]] redis_compiled_command compile_find(const redis_find_options& options = {}, redis_search_mode mode = redis_search_mode::rows) const;
    [[nodiscard]] redis_compiled_command compile_create_index() const;
    // Drops only the index, never its documents.
    [[nodiscard]] redis_compiled_command compile_drop_index() const;

private:
    template <typename>
    friend class redis_repository;
    explicit redis_search_mapping(detail::redis_mapping&& mapping) noexcept :
        mapping_(std::move(mapping)) {}
    void swap(redis_search_mapping& other) noexcept;
    void require_valid() const;

    detail::redis_mapping mapping_;
};

// Omitted expiration preserves an existing TTL; new entities are persistent.
struct redis_write_options final {
    std::optional<timeout_duration> ttl_{};
    bool persist_{false};
};

class redis_write_result final {
public:
    explicit constexpr redis_write_result(std::uint64_t affected_entities) noexcept :
        affected_entities_(affected_entities) {}
    [[nodiscard]] constexpr std::uint64_t affected_entities() const noexcept {
        return affected_entities_;
    }

private:
    std::uint64_t affected_entities_{};
};

namespace detail {

template <typename columns_type>
struct redis_primary_key_column_finder;

template <typename... columns>
struct redis_primary_key_column_finder<std::tuple<columns...>> final {
    using type = std::tuple_element_t<0, decltype(std::tuple_cat(std::conditional_t<columns::options.primary_key_, std::tuple<columns>, std::tuple<>>{}...))>;
};

template <typename entity_type>
using redis_primary_key_value_t = std::remove_cvref_t<typename redis_primary_key_column_finder<typename entity_type::columns_type>::type::value_type>;

}  // namespace detail

template <typename id_type, typename pk_value_type>
concept redis_primary_key_id =
    (detail::redis_column_value_kind<pk_value_type>() == detail::redis_column_kind::text &&
        ((std::convertible_to<const id_type&, std::string_view> && !std::same_as<std::remove_cvref_t<id_type>, std::nullptr_t>) ||
            std::same_as<std::remove_cvref_t<id_type>, pk_value_type>)) ||
    (detail::is_redis_entity_native_integer<pk_value_type> && detail::is_model_integer<std::remove_cvref_t<id_type>>);

namespace detail {
using ::ruvia::redis_primary_key_id;

template <typename pk_value_type, typename id_type>
    requires redis_primary_key_id<id_type, pk_value_type>
[[nodiscard]] std::string_view encode_redis_primary_key_id(const id_type& id, std::span<char, redis_scalar_scratch_size> scratch) {
    if constexpr (redis_column_value_kind<pk_value_type>() == redis_column_kind::text) {
        if constexpr (std::same_as<std::remove_cvref_t<id_type>, pk_value_type> && !std::convertible_to<const id_type&, std::string_view>) {
            const auto view = encode_redis_scalar(id, scratch);
            if (view.empty()) {
                throw std::invalid_argument("Redis entity ID must not be empty");
            }
            return view;
        } else {
            (void)scratch;
            if constexpr (std::is_pointer_v<std::remove_cvref_t<id_type>>) {
                if (id == nullptr) {
                    throw std::invalid_argument("Redis entity ID must not be null");
                }
            }
            const std::string_view view(id);
            if (view.empty()) {
                throw std::invalid_argument("Redis entity ID must not be empty");
            }
            return view;
        }
    } else {
        if (!std::in_range<pk_value_type>(id)) {
            throw std::invalid_argument("Redis primary key is out of range");
        }
        return encode_redis_scalar(static_cast<pk_value_type>(id), scratch);
    }
}

}  // namespace detail

template <typename entity_type>
class redis_repository final {
    static_assert(redis_entity<entity_type>, "Redis repositories require a redis_entity_base (RUVIA_REDIS_ENTITY) declaration");
    using pk_value_type = detail::redis_primary_key_value_t<entity_type>;

public:
    redis_repository(const redis_repository&) = delete;
    redis_repository& operator=(const redis_repository&) = delete;

    // A repository is tied to its worker operation scope; moving it transfers
    // its value registration and the borrowed mapping.
    redis_repository(redis_repository&& other) noexcept :
        executor_(other.executor_),
        mapping_(std::exchange(other.mapping_, nullptr)),
        registration_(std::move(other.registration_), *this) {}
    redis_repository& operator=(redis_repository&&) = delete;

    [[nodiscard]] task<redis_write_result> insert(const entity_type& entity, redis_write_options options = {}) const {
        detail::redis_scalar_scratch_type id_scratch;
        return write(write_mode::insert, detail::redis_entity_id(entity, id_scratch), entity, options);
    }

    [[nodiscard]] task<redis_write_result> upsert(const entity_type& entity, redis_write_options options = {}) const {
        detail::redis_scalar_scratch_type id_scratch;
        return write(write_mode::upsert, detail::redis_entity_id(entity, id_scratch), entity, options);
    }

    [[nodiscard]] task<redis_write_result> update(const entity_type& entity, redis_write_options options = {}) const {
        detail::redis_scalar_scratch_type id_scratch;
        return write(write_mode::update, detail::redis_entity_id(entity, id_scratch), entity, options);
    }

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<redis_write_result> update_by_id(const id_type& id, const entity_type& changes, redis_write_options options = {}) const {
        detail::redis_scalar_scratch_type id_scratch;
        return write(write_mode::update, detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch), changes, options);
    }

    // Direct primary-key lookup via HGETALL.
    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<std::optional<entity_type>> find_by_id(const id_type& id) const {
        detail::redis_scalar_scratch_type id_scratch;
        return fetch_by_encoded_id(detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch), {});
    }

    // Projected primary-key lookup via HMGET.
    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<std::optional<entity_type>> find_by_id(const id_type& id, argument_list<std::string_view> select_fields) const {
        detail::redis_scalar_scratch_type id_scratch;
        return fetch_by_encoded_id(detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch), select_fields.span());
    }

    [[nodiscard]] task<entity_rows<entity_type>> find(const redis_find_options& options = {}) const {
        auto mask = detail::build_redis_projection_mask<entity_type>(options.select_.view());
        auto args = search_mapping().compile_find(options).take_arguments();
        detail::redis_map_many<entity_type> mapper{{mapping().storage_prefix_, std::move(mask)}};
        return executor_.template command_mapped<entity_rows<entity_type>>(std::move(args), std::move(mapper));
    }

    [[nodiscard]] task<std::optional<entity_type>> find_first(const redis_find_options& options = {}) const {
        const bool plain = !options.order_.has_value() && !options.offset_ && !options.limit_;
        if (plain) {
            detail::redis_scalar_scratch_type id_scratch;
            if (const auto id = detail::redis_primary_key(mapping(), options.where_, id_scratch)) {
                if (!options.select_.empty()) {
                    std::vector<std::string_view> fields;
                    fields.reserve(options.select_.size());
                    for (const auto& item : options.select_.view()) {
                        fields.push_back(item.view());
                    }
                    return fetch_by_encoded_id(*id, fields);
                }
                return fetch_by_encoded_id(*id, {});
            }
        }
        auto mask = detail::build_redis_projection_mask<entity_type>(options.select_.view());
        auto args = search_mapping().compile_find(options, redis_search_mode::first).take_arguments();
        detail::redis_map_first<entity_type> mapper{{mapping().storage_prefix_, std::move(mask)}};
        return executor_.template command_mapped<std::optional<entity_type>>(std::move(args), std::move(mapper));
    }
    [[nodiscard]] task<std::pair<entity_rows<entity_type>, std::uint64_t>> find_and_count(const redis_find_options& options = {}) const {
        auto mask = detail::build_redis_projection_mask<entity_type>(options.select_.view());
        auto args = search_mapping().compile_find(options).take_arguments();
        detail::redis_map_search<entity_type> mapper{mapping().storage_prefix_, std::move(mask)};
        return executor_.template command_mapped<std::pair<entity_rows<entity_type>, std::uint64_t>>(std::move(args), std::move(mapper));
    }

    [[nodiscard]] task<std::uint64_t> count(const redis_find_options& options = {}) const {
        return executor_.template command_mapped<std::uint64_t>(search_mapping().compile_find(options, redis_search_mode::count).take_arguments(), detail::redis_orm_count_result);
    }

    [[nodiscard]] task<bool> exists(const redis_find_options& options = {}) const {
        if (!options.order_.has_value() && !options.offset_ && !options.limit_) {
            detail::redis_scalar_scratch_type id_scratch;
            if (const auto id = detail::redis_primary_key(mapping(), options.where_, id_scratch)) {
                const auto key = detail::redis_entity_key(mapping().storage_prefix_, *id);
                return executor_.exists(key);
            }
        }
        return executor_.template command_mapped<bool>(search_mapping().compile_find(options, redis_search_mode::count).take_arguments(), detail::redis_orm_exists_result);
    }

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<redis_write_result> delete_by_id(const id_type& id) const {
        detail::redis_scalar_scratch_type id_scratch;
        return delete_encoded_id(detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch));
    }

    [[nodiscard]] task<redis_write_result> remove(const entity_type& entity) const {
        detail::redis_scalar_scratch_type id_scratch;
        return delete_encoded_id(detail::redis_entity_id(entity, id_scratch));
    }

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<bool> expire_by_id(const id_type& id, timeout_duration ttl) const {
        detail::redis_scalar_scratch_type id_scratch;
        const auto key = detail::redis_entity_key(mapping().storage_prefix_, detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch));
        return executor_.expire(key, ttl);
    }

    template <typename id_type>
        requires redis_primary_key_id<id_type, pk_value_type>
    [[nodiscard]] task<redis_ttl> ttl_by_id(const id_type& id) const {
        detail::redis_scalar_scratch_type id_scratch;
        const auto key = detail::redis_entity_key(mapping().storage_prefix_, detail::encode_redis_primary_key_id<pk_value_type>(id, id_scratch));
        return executor_.pttl(key);
    }

    // Explicit schema management. Repository acquisition never creates an
    // index, and an existing index is reported by Redis.
    [[nodiscard]] task<void> create_index() const {
        return executor_.template command_mapped<void>(search_mapping().compile_create_index().take_arguments(), detail::redis_orm_status_result);
    }

    [[nodiscard]] task<void> drop_index() const {
        return executor_.template command_mapped<void>(search_mapping().compile_drop_index().take_arguments(), detail::redis_orm_status_result);
    }

private:
    friend class redis_executor;

    redis_repository(const redis_executor& executor_value, const redis_search_mapping& mapping_value) :
        executor_(executor_value),
        mapping_(&mapping_value),
        registration_(executor_value.registration_.scope(), *this) {
        mapping_value.require_valid();
        if (mapping_value.mapping_.columns_.data() != detail::redis_query_columns<entity_type>.data()) {
            throw std::invalid_argument("Redis search mapping was created for another entity");
        }
    }

    [[nodiscard]] const redis_search_mapping& search_mapping() const {
        if (mapping_ == nullptr) {
            throw std::logic_error("Redis repository has expired");
        }
        return *mapping_;
    }

    [[nodiscard]] const detail::redis_mapping& mapping() const {
        return search_mapping().mapping_;
    }

    void expire_capability() noexcept {
        mapping_ = nullptr;
    }

    [[nodiscard]] task<std::optional<entity_type>> fetch_by_encoded_id(std::string_view id, std::span<const std::string_view> select_fields) const {
        auto key = detail::redis_entity_key(mapping().storage_prefix_, id);
        if (select_fields.empty()) {
            const std::array<std::string_view, 2> command_args{"HGETALL", key};
            auto command = detail::make_owned_redis_command(command_args);
            detail::redis_map_one<entity_type> mapper{std::move(key), mapping().storage_prefix_.size()};
            return executor_.template command_mapped<std::optional<entity_type>>(std::move(command), std::move(mapper));
        }

        auto mask = detail::build_redis_projection_mask<entity_type>(select_fields);
        std::vector<std::string> requested_fields;
        requested_fields.reserve(select_fields.size() + 1U);
        for (const auto field : select_fields) {
            requested_fields.emplace_back(field);
        }
        bool pk_appended = false;
        detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename field_type, std::size_t index> {
            if constexpr (field_type::options.primary_key_) {
                if (!(*mask)[index]) {
                    requested_fields.emplace_back(field_type::name.view());
                    pk_appended = true;
                }
            }
        });
        std::vector<std::string> args;
        args.reserve(requested_fields.size() + 2U);
        args.emplace_back("HMGET");
        args.push_back(key);
        for (const auto& field : requested_fields) {
            args.push_back(field);
        }
        detail::redis_map_hmget<entity_type> mapper{std::move(key), mapping().storage_prefix_.size(), *mask, std::move(requested_fields), pk_appended};
        return executor_.template command_mapped<std::optional<entity_type>>(std::move(args), std::move(mapper));
    }

    [[nodiscard]] static task<redis_write_result> empty_write_result() {
        co_return redis_write_result(0);
    }

    [[nodiscard]] task<redis_write_result> delete_encoded_id(std::string_view id) const {
        return executor_.template script_mapped<redis_write_result>(detail::redis_orm_delete_script(), detail::make_redis_orm_delete_call(mapping().storage_prefix_, id), detail::redis_orm_delete_result);
    }

    enum class write_mode : std::uint8_t {
        insert,
        upsert,
        update,
    };

    // The write script's ARGV mode token.
    [[nodiscard]] static constexpr std::string_view write_mode_token(write_mode mode) {
        switch (mode) {
            case write_mode::insert:
                return "insert";
            case write_mode::upsert:
                return "upsert";
            case write_mode::update:
                return "update";
        }
        throw std::logic_error("invalid Redis write mode");
    }

    [[nodiscard]] task<redis_write_result> write(write_mode mode, std::string_view id, const entity_type& entity, redis_write_options options) const {
        registration_.require_active();
        const auto& active_mapping = search_mapping().mapping_;
        const auto should_write_column = [&](auto tag) {
            using column_type = decltype(tag);
            if constexpr (column_type::options.primary_key_) {
                return true;
            } else if (mode == write_mode::update) {
                return entity.template is_dirty<column_type::name>() && entity.template is_set<column_type::name>();
            } else {
                return entity.template is_set<column_type::name>();
            }
        };

        bool has_non_pk_writes = false;
        if (mode == write_mode::update) {
            detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t> {
                if constexpr (!column_type::options.primary_key_) {
                    if (should_write_column(column_type{})) {
                        has_non_pk_writes = true;
                    }
                }
            });
        }
        if (mode == write_mode::update && !has_non_pk_writes && !options.ttl_.has_value() && !options.persist_) {
            using pk_column_type = typename detail::redis_primary_key_column_finder<typename entity_type::columns_type>::type;
            if (entity.template is_set<pk_column_type::name>()) {
                detail::redis_scalar_scratch_type check_scratch;
                if (detail::encode_redis_scalar(entity.template get<pk_column_type::name>(), check_scratch) != id) {
                    throw std::invalid_argument("an entity update cannot change its ID");
                }
            }
            return registration_.attach(empty_write_result());
        }

        static constexpr std::size_t required = [] {
            std::size_t count = 0;
            detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t> {
                if constexpr (!column_type::options.nullable_) {
                    ++count;
                }
            });
            return count;
        }();
        std::size_t mutation_arguments = 0;
        detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t> {
            if (should_write_column(column_type{})) {
                constexpr auto kind = detail::redis_column_value_kind<typename column_type::value_type>();
                mutation_arguments += detail::redis_has_tag_shadow(kind) ? 6U : 3U;
            }
        });

        detail::redis_orm_write_builder builder(active_mapping.storage_prefix_, id, write_mode_token(mode), options, required, mutation_arguments);
        detail::redis_scalar_scratch_type scalar_scratch;
        builder.append_arg(detail::encode_redis_scalar(required, scalar_scratch));
        detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t> {
            if constexpr (!column_type::options.nullable_) {
                builder.append_arg(column_type::name.view());
            }
        });

        const auto& column_index_kinds = active_mapping.column_index_kinds_;
        detail::for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t index> {
            constexpr auto value_kind = detail::redis_column_value_kind<typename column_type::value_type>();
            const auto field = column_type::name.view();
            const bool numeric_index = column_index_kinds[index] == redis_index_kind::numeric;
            if constexpr (column_type::options.primary_key_) {
                if (mode == write_mode::update && entity.template is_set<column_type::name>() && detail::encode_redis_scalar(entity.template get<column_type::name>(), scalar_scratch) != id) {
                    throw std::invalid_argument("an entity update cannot change its ID");
                }
                builder.append_field(field, id, value_kind, numeric_index);
            } else if (should_write_column(column_type{})) {
                if (entity.template is_null<column_type::name>()) {
                    builder.append_field(field, std::nullopt, value_kind, numeric_index);
                } else {
                    const auto& scalar = entity.template get<column_type::name>();
                    std::string_view value;
                    if constexpr (value_kind == detail::redis_column_kind::float32) {
                        // Search parses NUMERIC hash fields as doubles.
                        value = numeric_index ? detail::encode_redis_number(static_cast<double>(scalar), scalar_scratch) : detail::encode_redis_scalar(scalar, scalar_scratch);
                    } else {
                        value = detail::encode_redis_scalar(scalar, scalar_scratch);
                    }
                    builder.append_field(field, value, value_kind, numeric_index);
                }
            }
        });

        return executor_.template script_mapped<redis_write_result>(detail::redis_orm_write_script(), std::move(builder).finish(), detail::redis_orm_exec_result);
    }

    redis_executor executor_;
    const redis_search_mapping* mapping_;
    ::ruvia::capability_registration<&redis_repository::expire_capability> registration_;
};

template <typename entity_type>
redis_repository<entity_type> redis_executor::repository(const redis_search_mapping& mapping_value RUVIA_LIFETIMEBOUND) const {
    registration_.require_active();
    return redis_repository<entity_type>(*this, mapping_value);
}

template <typename entity_type>
redis_repository<entity_type> redis_executor::repository() const {
    // Immutable after initialization and only read, so every worker shares it.
    static const redis_search_mapping mapping = redis_search_mapping::create<entity_type>();
    return repository<entity_type>(mapping);
}

}  // namespace ruvia

#endif  // RUVIA_ENABLE_REDIS
