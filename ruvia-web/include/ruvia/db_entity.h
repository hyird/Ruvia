#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <array>
#include <bitset>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/borrowed_text.h"
#include "ruvia/data_common.h"
#include "ruvia/db_expr.h"
#include "ruvia/db_result.h"
#include "ruvia/fixed_string.h"
#include "ruvia/model_containers.h"
#include "ruvia/model_scalars.h"
#include "ruvia/model_schema.h"

namespace ruvia {

enum class db_relation_kind : unsigned char { one_to_one,
    many_to_one,
    one_to_many,
    many_to_many };

enum class db_generated_type : unsigned char { none,
    stored,
    virtual_ };

// Model-level option: binds a RUVIA_MODEL to a SQL table.
template <fixed_string table>
struct db_table_option final {
    static_assert(!table.view().empty(), "RUVIA_DB_TABLE requires a non-empty table name");
    using ruvia_model_level_option_marker_type = void;
    using ruvia_db_table_option_marker_type = void;
    static constexpr auto name = table;
};

// Field-level DB column options (usable inside RUVIA_REQUIRED_FIELD / RUVIA_OPTIONAL_FIELD).
struct db_column_identity_option final {
    using ruvia_model_option_marker_type = void;
};

struct db_column_create_date_option final {
    using ruvia_model_option_marker_type = void;
};

struct db_column_update_date_option final {
    using ruvia_model_option_marker_type = void;
};

struct db_column_delete_date_option final {
    using ruvia_model_option_marker_type = void;
};

struct db_column_version_option final {
    using ruvia_model_option_marker_type = void;
};

template <fixed_string column_name_value>
struct db_column_name_option final {
    static_assert(!column_name_value.view().empty(), "RUVIA_DB_COLUMN requires a non-empty column name");
    using ruvia_model_option_marker_type = void;
    using ruvia_db_column_name_marker_type = void;
    static constexpr auto value = column_name_value;
};

template <db_data_type type_value>
struct db_column_data_type_option final {
    using ruvia_model_option_marker_type = void;
    using ruvia_db_data_type_marker_type = void;
    static constexpr db_data_type value = type_value;
};

template <std::size_t length_value>
struct db_column_length_option final {
    using ruvia_model_option_marker_type = void;
    using ruvia_db_length_marker_type = void;
    static constexpr std::size_t value = length_value;
};

template <unsigned precision_value, unsigned scale_value = 0>
struct db_column_precision_option final {
    using ruvia_model_option_marker_type = void;
    using ruvia_db_precision_marker_type = void;
    static constexpr unsigned precision = precision_value;
    static constexpr unsigned scale = scale_value;
};

template <fixed_string enum_name_value>
struct db_column_enum_option final {
    using ruvia_model_option_marker_type = void;
    using ruvia_db_enum_marker_type = void;
    static constexpr auto value = enum_name_value;
};

template <fixed_string default_expr_value>
struct db_column_default_option final {
    using ruvia_model_option_marker_type = void;
    using ruvia_db_default_marker_type = void;
    static constexpr auto value = default_expr_value;
};

template <db_generated_type generated_value, fixed_string expr_value = fixed_string{""}>
struct db_column_generated_option final {
    using ruvia_model_option_marker_type = void;
    using ruvia_db_generated_marker_type = void;
    static constexpr db_generated_type value = generated_value;
    static constexpr auto expression = expr_value;
};

template <fixed_string local_name, fixed_string referenced_name>
struct db_join_column final {
    static constexpr auto local = local_name;
    static constexpr auto referenced = referenced_name;
};

template <typename... j_type>
struct db_join_columns final {
    using tuple_type = std::tuple<j_type...>;
};

template <fixed_string field_name>
struct db_inverse final {
    static constexpr auto name = field_name;
};

namespace detail {

template <typename t_type>
struct is_db_inverse : std::false_type {};
template <fixed_string n>
struct is_db_inverse<db_inverse<n>> : std::true_type {};

template <typename t_type>
struct db_inverse_name {
    static constexpr auto value = fixed_string{""};
};
template <fixed_string n>
struct db_inverse_name<db_inverse<n>> {
    static constexpr auto value = n;
};

template <typename... t_type>
struct relation_join_tuple {
    using type = std::tuple<t_type...>;
};
template <typename t_type>
    requires requires { typename t_type::tuple_type; }
struct relation_join_tuple<t_type> {
    using type = typename t_type::tuple_type;
};

template <typename... t_type>
struct first_inverse_name {
    static constexpr auto value = fixed_string{""};
};
template <typename t_type, typename... rest_type>
struct first_inverse_name<t_type, rest_type...> {
    static constexpr auto value = [] {
        if constexpr (is_db_inverse<t_type>::value) {
            return db_inverse_name<t_type>::value;
        } else {
            return first_inverse_name<rest_type...>::value;
        }
    }();
};

template <typename t_type, bool collection = false>
struct db_relation_slot final {
    enum class state_type : unsigned char { unset,
        null,
        value };
    using stored_type = std::conditional_t<collection, model_array<t_type>, t_type>;
    using pointer = std::unique_ptr<stored_type>;

    db_relation_slot() noexcept = default;
    db_relation_slot(const db_relation_slot&) = delete;
    db_relation_slot& operator=(const db_relation_slot&) = delete;
    db_relation_slot(db_relation_slot&& other) noexcept :
        state_(std::exchange(other.state_, state_type::unset)),
        value_(std::move(other.value_)) {}
    db_relation_slot& operator=(db_relation_slot&& other) noexcept {
        if (this != &other) {
            state_ = std::exchange(other.state_, state_type::unset);
            value_ = std::move(other.value_);
        }
        return *this;
    }

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept {
        if (!value_) {
            return false;
        }
        return address_within_range(address, value_.get(), sizeof(stored_type)) || model_move_guard::owns(*value_, address);
    }

    [[nodiscard]] db_relation_slot clone() const {
        db_relation_slot copy;
        if (state_ == state_type::value) {
            copy.value_ = std::make_unique<stored_type>(value_->clone());
        }
        copy.state_ = state_;
        return copy;
    }

    [[nodiscard]] bool equal(const db_relation_slot& other) const {
        if (state_ != other.state_) {
            return false;
        }
        if (state_ != state_type::value) {
            return true;
        }
        return model_values_equal(*value_, *other.value_);
    }

    [[nodiscard]] bool is_present() const noexcept {
        return state_ != state_type::unset;
    }
    [[nodiscard]] bool is_null() const noexcept {
        return state_ == state_type::null;
    }
    [[nodiscard]] bool has_value() const noexcept {
        return state_ == state_type::value;
    }

    [[nodiscard]] const stored_type& get() const& {
        if (state_ != state_type::value) {
            throw std::logic_error("database entity relation is not loaded");
        }
        return *value_;
    }

    [[nodiscard]] const stored_type* try_get() const& noexcept {
        return state_ == state_type::value ? value_.get() : nullptr;
    }

    [[nodiscard]] stored_type take() && {
        if (state_ != state_type::value) {
            throw std::logic_error("database entity relation is not loaded");
        }
        auto taken = std::move(*value_);
        reset();
        return taken;
    }

    [[nodiscard]] std::optional<stored_type> try_take() && {
        if (state_ != state_type::value) {
            reset();
            return std::nullopt;
        }
        auto taken = std::move(*value_);
        reset();
        return std::optional<stored_type>(std::in_place, std::move(taken));
    }

    [[nodiscard]] stored_type& emplace() & {
        value_ = std::make_unique<stored_type>();
        state_ = state_type::value;
        return *value_;
    }

    [[nodiscard]] stored_type& ensure() & {
        if (state_ != state_type::value) {
            value_ = std::make_unique<stored_type>();
            state_ = state_type::value;
        }
        return *value_;
    }

    [[nodiscard]] stored_type& mutable_value() & {
        if (state_ != state_type::value) {
            throw std::logic_error("database entity relation is not loaded");
        }
        return *value_;
    }

    void set_null() noexcept
        requires(!collection)
    {
        value_.reset();
        state_ = state_type::null;
    }

    void reset() noexcept {
        value_.reset();
        state_ = state_type::unset;
    }

    state_type state_{state_type::unset};
    pointer value_;
};

}  // namespace detail

template <fixed_string table, typename owner, typename inverse_type>
struct db_join_table final {
    static constexpr auto name = table;
    using owner_columns_type = typename owner::tuple_type;
    using inverse_columns_type = typename inverse_type::tuple_type;
};

namespace detail {
template <typename t_type>
struct is_db_join_table : std::false_type {};
template <fixed_string n, typename o_type, typename i_type>
struct is_db_join_table<db_join_table<n, o_type, i_type>> : std::true_type {};
}  // namespace detail

template <fixed_string field_name, typename target_type, typename... js_type>
struct db_many_to_one final {
    using ruvia_model_level_option_marker_type = void;
    using ruvia_model_extension_slot_type = detail::db_relation_slot<target_type, false>;
    static constexpr auto name = field_name;
    using target_entity_type = target_type;
    using join_columns_type = std::tuple<js_type...>;
    static constexpr auto kind = db_relation_kind::many_to_one;
    static constexpr bool is_collection = false;
    static constexpr bool is_owning = true;
    static constexpr auto inverse_name = fixed_string{""};
};

template <fixed_string field_name, typename target_type, typename... mapping_type>
struct db_one_to_one final {
    using ruvia_model_level_option_marker_type = void;
    using ruvia_model_extension_slot_type = detail::db_relation_slot<target_type, false>;
    static constexpr auto name = field_name;
    using target_entity_type = target_type;
    static constexpr auto kind = db_relation_kind::one_to_one;
    static constexpr bool is_collection = false;
    static constexpr bool is_owning = !(sizeof...(mapping_type) == 1 && (detail::is_db_inverse<mapping_type>::value && ...));
    using join_columns_type = typename detail::relation_join_tuple<mapping_type...>::type;
    static constexpr auto inverse_name = detail::first_inverse_name<mapping_type...>::value;
};

template <fixed_string field_name, typename target_type, fixed_string inverse>
struct db_one_to_many final {
    using ruvia_model_level_option_marker_type = void;
    using ruvia_model_extension_slot_type = detail::db_relation_slot<target_type, true>;
    static constexpr auto name = field_name;
    using target_entity_type = target_type;
    static constexpr auto kind = db_relation_kind::one_to_many;
    static constexpr bool is_collection = true;
    static constexpr bool is_owning = false;
    static constexpr auto inverse_name = inverse;
    using join_columns_type = std::tuple<>;
};

template <fixed_string field_name, typename target_type, typename mapping_type>
struct db_many_to_many final {
    using ruvia_model_level_option_marker_type = void;
    using ruvia_model_extension_slot_type = detail::db_relation_slot<target_type, true>;
    static constexpr auto name = field_name;
    using target_entity_type = target_type;
    using join_table_type = mapping_type;
    static constexpr auto kind = db_relation_kind::many_to_many;
    static constexpr bool is_collection = true;
    static constexpr bool is_owning = detail::is_db_join_table<mapping_type>::value;
    static constexpr auto inverse_name = [] {
        if constexpr (detail::is_db_inverse<mapping_type>::value) {
            return mapping_type::name;
        } else {
            return fixed_string{""};
        }
    }();
    using join_columns_type = std::tuple<>;
};

namespace detail {

template <typename enum_name_type = fixed_string<1>, typename default_expression_type = fixed_string<1>, typename generated_expression_type = fixed_string<1>>
struct db_column_options final {
    db_data_type data_type_{db_data_type::inferred};
    bool primary_key_{false};
    bool identity_{false};
    db_generated_type generated_type_{db_generated_type::none};
    bool nullable_{false};
    bool read_only_{false};
    bool create_date_{false};
    bool update_date_{false};
    bool delete_date_{false};
    bool version_{false};
    std::size_t length_{0};
    unsigned precision_{0};
    unsigned scale_{0};
    enum_name_type enum_name_{};
    default_expression_type default_expression_{};
    generated_expression_type generated_expression_{};
    constexpr bool operator==(const db_column_options&) const = default;
};

}  // namespace detail

template <typename t_type>
struct is_db_relation : std::false_type {};
template <fixed_string name, typename target_type, typename... joins_type>
struct is_db_relation<db_many_to_one<name, target_type, joins_type...>> : std::true_type {};
template <fixed_string name, typename target_type, typename... mapping_type>
struct is_db_relation<db_one_to_one<name, target_type, mapping_type...>> : std::true_type {};
template <fixed_string name, typename target_type, fixed_string inverse>
struct is_db_relation<db_one_to_many<name, target_type, inverse>> : std::true_type {};
template <fixed_string name, typename target_type, typename mapping_type>
struct is_db_relation<db_many_to_many<name, target_type, mapping_type>> : std::true_type {};

namespace detail {

template <typename t_type>
struct is_db_array : std::false_type {};
template <typename element_type>
    requires(!std::same_as<element_type, std::byte>)
struct is_db_array<std::vector<element_type>> : std::true_type {
    using value_type = element_type;
};
template <typename t_type>
    requires is_ruvia_array<t_type>
struct is_db_array<t_type> : std::true_type {
    using value_type = typename ruvia_array_traits<t_type>::value_type;
};
template <typename t_type>
inline constexpr bool is_db_array_v = is_db_array<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
consteval db_data_type infer_db_entity_data_type() noexcept {
    if constexpr (std::same_as<t_type, bool>) {
        return db_data_type::boolean;
    } else if constexpr (std::same_as<t_type, std::int8_t> || std::same_as<t_type, std::uint8_t> || std::same_as<t_type, std::int16_t>) {
        return db_data_type::small_int;
    } else if constexpr (std::same_as<t_type, std::uint16_t> || std::same_as<t_type, std::int32_t>) {
        return db_data_type::integer;
    } else if constexpr (std::same_as<t_type, std::uint32_t> || std::same_as<t_type, std::int64_t>) {
        return db_data_type::big_int;
    } else if constexpr (std::same_as<t_type, std::uint64_t> || std::same_as<t_type, decimal>) {
        return db_data_type::numeric;
    } else if constexpr (std::same_as<t_type, float>) {
        return db_data_type::real;
    } else if constexpr (std::same_as<t_type, double>) {
        return db_data_type::double_;
    } else if constexpr (std::same_as<t_type, std::string> || enum_model<t_type>) {
        return db_data_type::text;
    } else if constexpr (std::same_as<t_type, std::vector<std::byte>>) {
        return db_data_type::bytea;
    } else if constexpr (std::same_as<t_type, uuid>) {
        return db_data_type::uuid;
    } else if constexpr (std::same_as<t_type, civil_date>) {
        return db_data_type::date;
    } else if constexpr (std::same_as<t_type, utc_seconds> || std::same_as<t_type, utc_milliseconds> || std::same_as<t_type, utc_microseconds>) {
        return db_data_type::timestamp_tz;
    } else if constexpr (is_db_array_v<t_type>) {
        return db_data_type::array;
    } else {
        return db_data_type::inferred;
    }
}

template <typename t_type>
struct db_entity_type_traits {
    using value_type = t_type;
    static constexpr db_data_type data_type = infer_db_entity_data_type<t_type>();
};
template <typename t_type>
struct db_entity_type_traits<std::optional<t_type>> {
    using value_type = typename db_entity_type_traits<t_type>::value_type;
    static constexpr db_data_type data_type = db_entity_type_traits<t_type>::data_type;
};

template <typename c_type>
consteval bool is_writable_db_column() noexcept {
    return c_type::options.generated_type_ == db_generated_type::none && !c_type::options.read_only_;
}

template <typename c_type>
consteval bool is_conflict_updatable_db_column() noexcept {
    return !c_type::options.primary_key_ && !c_type::options.identity_ && is_writable_db_column<c_type>();
}

template <typename c_type>
consteval bool is_numeric_db_column() noexcept {
    return !is_db_array_v<typename c_type::value_type> && (c_type::data_type == db_data_type::small_int || c_type::data_type == db_data_type::integer || c_type::data_type == db_data_type::big_int || c_type::data_type == db_data_type::numeric || c_type::data_type == db_data_type::real || c_type::data_type == db_data_type::double_);
}

consteval bool is_integer_db_data_type(db_data_type type) noexcept {
    return type == db_data_type::small_int || type == db_data_type::integer || type == db_data_type::big_int;
}

template <typename t_type>
consteval bool valid_db_column_options(const auto& options) noexcept {
    const auto data_type = options.data_type_ == db_data_type::inferred ? db_entity_type_traits<t_type>::data_type : options.data_type_;
    const bool integer = !is_db_array_v<t_type> && is_integer_db_data_type(data_type);
    const bool computed = options.generated_type_ != db_generated_type::none;
    const bool writable = !computed && !options.read_only_;
    const int lifecycle_flags = int{options.create_date_} + int{options.update_date_} + int{options.delete_date_} + int{options.version_};
    const bool repository_stamped = options.update_date_ || options.delete_date_ || options.version_;
    return !(options.identity_ && computed) && !(options.read_only_ && (options.identity_ || computed)) && (options.enum_name_.view().empty() || options.data_type_ == db_data_type::inferred || options.data_type_ == db_data_type::array) && (!options.identity_ || (integer && !options.nullable_)) && (!options.version_ || (integer && !options.nullable_)) && (!options.primary_key_ || (!options.nullable_ && !options.delete_date_)) && (!options.delete_date_ || options.nullable_) && lifecycle_flags <= 1 && (!repository_stamped || writable);
}

constexpr std::string_view unqualified_db_name(std::string_view name) noexcept {
    const auto dot = name.rfind('.');
    return dot == std::string_view::npos ? name : name.substr(dot + 1);
}

template <template <typename> class predicate_type, typename... ts_type>
struct tuple_filter;
template <template <typename> class predicate_type>
struct tuple_filter<predicate_type> {
    using type = std::tuple<>;
};
template <template <typename> class predicate_type, typename t_type, typename... ts_type>
struct tuple_filter<predicate_type, t_type, ts_type...> {
    using tail = typename tuple_filter<predicate_type, ts_type...>::type;
    using type = std::conditional_t<predicate_type<t_type>::value, decltype(std::tuple_cat(std::declval<std::tuple<t_type>>(), std::declval<tail>())), tail>;
};
template <template <typename> class predicate_type, typename tuple_type>
struct tuple_filter_from_tuple;
template <template <typename> class predicate_type, typename... ts_type>
struct tuple_filter_from_tuple<predicate_type, std::tuple<ts_type...>> {
    using type = typename tuple_filter<predicate_type, ts_type...>::type;
};

template <typename t_type>
struct is_db_table_option : std::false_type {};
template <fixed_string t>
struct is_db_table_option<db_table_option<t>> : std::true_type {};

template <typename t_type>
constexpr bool is_db_column_name_opt = requires { typename t_type::ruvia_db_column_name_marker_type; };
template <typename t_type>
constexpr bool is_db_data_type_opt = requires { typename t_type::ruvia_db_data_type_marker_type; };
template <typename t_type>
constexpr bool is_db_length_opt = requires { typename t_type::ruvia_db_length_marker_type; };
template <typename t_type>
constexpr bool is_db_precision_opt = requires { typename t_type::ruvia_db_precision_marker_type; };
template <typename t_type>
constexpr bool is_db_enum_opt = requires { typename t_type::ruvia_db_enum_marker_type; };
template <typename t_type>
constexpr bool is_db_default_opt = requires { typename t_type::ruvia_db_default_marker_type; };
template <typename t_type>
constexpr bool is_db_generated_opt = requires { typename t_type::ruvia_db_generated_marker_type; };

template <auto fallback_name, typename... opts>
consteval auto extract_db_column_name() noexcept {
    constexpr auto count = (std::size_t{is_db_column_name_opt<opts>} + ... + 0);
    static_assert(count <= 1, "a field may have at most one RUVIA_DB_COLUMN");
    if constexpr (count == 0) {
        return fallback_name;
    } else {
        auto pick = []<typename first_opt, typename... rest_opts>(auto& self) consteval {
            if constexpr (is_db_column_name_opt<first_opt>) {
                return first_opt::value;
            } else {
                return self.template operator()<rest_opts...>(self);
            }
        };
        return pick.template operator()<opts...>(pick);
    }
}

template <typename... opts>
consteval auto extract_db_generated_expr() noexcept {
    constexpr auto count = (std::size_t{is_db_generated_opt<opts>} + ... + 0);
    static_assert(count <= 1, "a field may have at most one RUVIA_DB_GENERATED");
    if constexpr (count == 0) {
        return fixed_string{""};
    } else {
        auto pick = []<typename first_opt, typename... rest_opts>(auto& self) consteval {
            if constexpr (is_db_generated_opt<first_opt>) {
                return first_opt::expression;
            } else {
                return self.template operator()<rest_opts...>(self);
            }
        };
        return pick.template operator()<opts...>(pick);
    }
}

template <typename... opts>
consteval auto extract_db_enum_name() noexcept {
    constexpr auto count = (std::size_t{is_db_enum_opt<opts>} + ... + 0);
    static_assert(count <= 1, "a field may have at most one RUVIA_DB_ENUM");
    if constexpr (count == 0) {
        return fixed_string{""};
    } else {
        auto pick = []<typename first_opt, typename... rest_opts>(auto& self) consteval {
            if constexpr (is_db_enum_opt<first_opt>) {
                return first_opt::value;
            } else {
                return self.template operator()<rest_opts...>(self);
            }
        };
        return pick.template operator()<opts...>(pick);
    }
}

template <typename... opts>
consteval auto extract_db_default_expr() noexcept {
    constexpr auto count = (std::size_t{is_db_default_opt<opts>} + ... + 0);
    static_assert(count <= 1, "a field may have at most one RUVIA_DB_DEFAULT");
    if constexpr (count == 0) {
        return fixed_string{""};
    } else {
        auto pick = []<typename first_opt, typename... rest_opts>(auto& self) consteval {
            if constexpr (is_db_default_opt<first_opt>) {
                return first_opt::value;
            } else {
                return self.template operator()<rest_opts...>(self);
            }
        };
        return pick.template operator()<opts...>(pick);
    }
}

template <typename... opts>
consteval auto build_db_column_options_from_pack() noexcept {
    static_assert((std::size_t{is_db_data_type_opt<opts>} + ... + 0) <= 1, "a field may have at most one RUVIA_DB_TYPE");
    static_assert((std::size_t{is_db_length_opt<opts>} + ... + 0) <= 1, "a field may have at most one RUVIA_DB_LENGTH");
    static_assert((std::size_t{is_db_precision_opt<opts>} + ... + 0) <= 1, "a field may have at most one RUVIA_DB_PRECISION");
    static_assert((std::size_t{is_db_generated_opt<opts>} + ... + 0) <= 1, "a field may have at most one RUVIA_DB_GENERATED");
    constexpr auto enum_name = extract_db_enum_name<opts...>();
    constexpr auto default_expr = extract_db_default_expr<opts...>();
    constexpr auto generated_expr = extract_db_generated_expr<opts...>();
    db_column_options<std::remove_const_t<decltype(enum_name)>, std::remove_const_t<decltype(default_expr)>, std::remove_const_t<decltype(generated_expr)>> out{};
    out.primary_key_ = (std::same_as<opts, field_primary_key> || ... || false);
    out.identity_ = (std::same_as<opts, db_column_identity_option> || ... || false);
    out.nullable_ = (std::same_as<opts, field_nullable> || ... || false);
    out.read_only_ = (std::same_as<opts, field_read_only> || ... || false);
    out.create_date_ = (std::same_as<opts, db_column_create_date_option> || ... || false);
    out.update_date_ = (std::same_as<opts, db_column_update_date_option> || ... || false);
    out.delete_date_ = (std::same_as<opts, db_column_delete_date_option> || ... || false);
    out.version_ = (std::same_as<opts, db_column_version_option> || ... || false);
    (([&] {
        if constexpr (is_db_data_type_opt<opts>) {
            out.data_type_ = opts::value;
        } else if constexpr (is_db_length_opt<opts>) {
            out.length_ = opts::value;
        } else if constexpr (is_db_precision_opt<opts>) {
            out.precision_ = opts::precision;
            out.scale_ = opts::scale;
        } else if constexpr (is_db_generated_opt<opts>) {
            out.generated_type_ = opts::value;
        }
    }()),
        ...);
    out.enum_name_ = enum_name;
    out.default_expression_ = default_expr;
    out.generated_expression_ = generated_expr;
    return out;
}

template <auto fallback_name, typename options_tuple>
struct extract_db_column_name_helper;
template <auto fallback_name, typename... opts>
struct extract_db_column_name_helper<fallback_name, std::tuple<opts...>> final {
    static constexpr auto value = extract_db_column_name<fallback_name, opts...>();
};

template <typename options_tuple>
struct build_db_column_options_helper;
template <typename... opts>
struct build_db_column_options_helper<std::tuple<opts...>> final {
    static constexpr auto value = build_db_column_options_from_pack<opts...>();
};

// Adapts one RUVIA_MODEL field descriptor into the SQL column descriptor surface.
template <typename field_desc>
struct db_model_column final {
    static constexpr auto name = field_desc::source_name;
    static constexpr auto sql_name = extract_db_column_name_helper<field_desc::source_name, typename field_desc::options_type::all_options_tuple>::value;
    using value_type = typename field_desc::value_type;
    static constexpr auto options = build_db_column_options_helper<typename field_desc::options_type::all_options_tuple>::value;
    static constexpr db_data_type data_type = options.data_type_ == db_data_type::inferred ? db_entity_type_traits<value_type>::data_type : options.data_type_;
    static constexpr bool is_valid = db_mapped_value<value_type> && !is_optional_v<value_type> && valid_db_column_options<value_type>(options);
};

template <typename schema_type>
struct db_columns_from_schema;
template <typename... field_descs>
struct db_columns_from_schema<model_schema<field_descs...>> final {
    using type = std::tuple<db_model_column<field_descs>...>;
    static constexpr bool unique_sql_names = []() consteval {
        constexpr std::array<std::string_view, sizeof...(field_descs)> names{db_model_column<field_descs>::sql_name.view()...};
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (names[i].empty()) {
                return false;
            }
            for (std::size_t j = i + 1; j < names.size(); ++j) {
                if (names[i] == names[j]) {
                    return false;
                }
            }
        }
        return true;
    }();
    static constexpr bool all_valid = (db_model_column<field_descs>::is_valid && ... && true) && unique_sql_names;
    static constexpr bool valid_lifecycle_counts =
        ((std::size_t{db_model_column<field_descs>::options.create_date_} + ... + 0) <= 1) &&
        ((std::size_t{db_model_column<field_descs>::options.update_date_} + ... + 0) <= 1) &&
        ((std::size_t{db_model_column<field_descs>::options.delete_date_} + ... + 0) <= 1) &&
        ((std::size_t{db_model_column<field_descs>::options.version_} + ... + 0) <= 1);
};

template <ruvia_model model_type>
struct db_model_basic_traits final {
    using columns_helper = db_columns_from_schema<typename model_type::ruvia_model_schema_type>;
    using columns_type = typename columns_helper::type;
    using table_options_type = typename tuple_filter_from_tuple<is_db_table_option, typename model_type::ruvia_model_options_type>::type;
    using relations_type = typename tuple_filter_from_tuple<is_db_relation, typename model_type::ruvia_model_options_type>::type;

    static constexpr bool has_table = std::tuple_size_v<table_options_type> == 1;
    static constexpr bool valid_columns = columns_helper::all_valid;
    static constexpr bool valid_basic = has_table && valid_columns && columns_helper::valid_lifecycle_counts;
};

template <typename columns_type>
consteval bool unique_db_join_columns_check() {
    constexpr auto count = std::tuple_size_v<columns_type>;
    std::array<std::string_view, count> local{}, referenced{};
    for_each_descriptor<columns_type>([&]<typename column_type, std::size_t i> {
        local[i] = column_type::local.view();
        referenced[i] = column_type::referenced.view();
    });
    for (std::size_t i = 0; i < count; ++i) {
        if (local[i].empty() || referenced[i].empty()) {
            return false;
        }
        for (std::size_t j = i + 1; j < count; ++j) {
            if (local[i] == local[j] || referenced[i] == referenced[j]) {
                return false;
            }
        }
    }
    return true;
}

template <typename source, typename target, typename columns_type>
consteval bool valid_direct_join_columns_check() {
    if constexpr (std::tuple_size_v<columns_type> == 0 || !unique_db_join_columns_check<columns_type>()) {
        return false;
    } else {
        using src_cols = typename db_model_basic_traits<source>::columns_type;
        using dst_cols = typename db_model_basic_traits<target>::columns_type;
        bool ok = true;
        for_each_descriptor<columns_type>([&]<typename jc, std::size_t> {
            constexpr auto li = descriptor_index<src_cols, jc::local>();
            constexpr auto ri = descriptor_index<dst_cols, jc::referenced>();
            if constexpr (li >= std::tuple_size_v<src_cols> || ri >= std::tuple_size_v<dst_cols>) {
                ok = false;
            } else {
                using l_val = typename std::tuple_element_t<li, src_cols>::value_type;
                using r_val = typename std::tuple_element_t<ri, dst_cols>::value_type;
                if constexpr (!std::same_as<l_val, r_val>) {
                    ok = false;
                }
            }
        });
        return ok;
    }
}

template <typename source, typename target, typename owner_cols, typename inverse_cols>
consteval bool valid_join_table_columns_check() {
    if constexpr (std::tuple_size_v<owner_cols> == 0 || std::tuple_size_v<inverse_cols> == 0 ||
        !unique_db_join_columns_check<owner_cols>() || !unique_db_join_columns_check<inverse_cols>()) {
        return false;
    } else {
        using src_cols = typename db_model_basic_traits<source>::columns_type;
        using dst_cols = typename db_model_basic_traits<target>::columns_type;
        bool ok = true;
        for_each_descriptor<owner_cols>([&]<typename left_type, std::size_t> {
            for_each_descriptor<inverse_cols>([&]<typename right_type, std::size_t> {
                if (left_type::local.view() == right_type::local.view()) {
                    ok = false;
                }
            });
            if constexpr (descriptor_index<src_cols, left_type::referenced>() >= std::tuple_size_v<src_cols>) {
                ok = false;
            }
        });
        for_each_descriptor<inverse_cols>([&]<typename right_type, std::size_t> {
            if constexpr (descriptor_index<dst_cols, right_type::referenced>() >= std::tuple_size_v<dst_cols>) {
                ok = false;
            }
        });
        return ok;
    }
}

template <typename source, typename relation_type>
consteval bool is_valid_db_relation() {
    using target_type = typename relation_type::target_entity_type;
    if constexpr (!ruvia_model<target_type>) {
        return false;
    } else if constexpr (!db_model_basic_traits<target_type>::valid_basic) {
        return false;
    } else if constexpr (relation_type::kind == db_relation_kind::many_to_one) {
        return valid_direct_join_columns_check<source, target_type, typename relation_type::join_columns_type>();
    } else if constexpr (relation_type::kind == db_relation_kind::one_to_one && relation_type::is_owning) {
        return valid_direct_join_columns_check<source, target_type, typename relation_type::join_columns_type>();
    } else if constexpr (relation_type::kind == db_relation_kind::one_to_many) {
        using target_rels = typename db_model_basic_traits<target_type>::relations_type;
        constexpr auto inv_idx = descriptor_index<target_rels, relation_type::inverse_name>();
        if constexpr (inv_idx >= std::tuple_size_v<target_rels>) {
            return false;
        } else {
            using inv_type = std::tuple_element_t<inv_idx, target_rels>;
            if constexpr (inv_type::kind != db_relation_kind::many_to_one || !inv_type::is_owning || !std::same_as<typename inv_type::target_entity_type, source>) {
                return false;
            } else {
                return valid_direct_join_columns_check<target_type, source, typename inv_type::join_columns_type>();
            }
        }
    } else if constexpr (relation_type::kind == db_relation_kind::one_to_one && !relation_type::is_owning) {
        using target_rels = typename db_model_basic_traits<target_type>::relations_type;
        constexpr auto inv_idx = descriptor_index<target_rels, relation_type::inverse_name>();
        if constexpr (inv_idx >= std::tuple_size_v<target_rels>) {
            return false;
        } else {
            using inv_type = std::tuple_element_t<inv_idx, target_rels>;
            if constexpr (inv_type::kind != db_relation_kind::one_to_one || !inv_type::is_owning || !std::same_as<typename inv_type::target_entity_type, source>) {
                return false;
            } else {
                return valid_direct_join_columns_check<target_type, source, typename inv_type::join_columns_type>();
            }
        }
    } else if constexpr (relation_type::kind == db_relation_kind::many_to_many && relation_type::is_owning) {
        using table = typename relation_type::join_table_type;
        return !table::name.view().empty() && valid_join_table_columns_check<source, target_type, typename table::owner_columns_type, typename table::inverse_columns_type>();
    } else if constexpr (relation_type::kind == db_relation_kind::many_to_many && !relation_type::is_owning) {
        using target_rels = typename db_model_basic_traits<target_type>::relations_type;
        constexpr auto inv_idx = descriptor_index<target_rels, relation_type::inverse_name>();
        if constexpr (inv_idx >= std::tuple_size_v<target_rels>) {
            return false;
        } else {
            using inv_type = std::tuple_element_t<inv_idx, target_rels>;
            if constexpr (inv_type::kind != db_relation_kind::many_to_many || !inv_type::is_owning || !std::same_as<typename inv_type::target_entity_type, source>) {
                return false;
            } else {
                using table = typename inv_type::join_table_type;
                return !table::name.view().empty() && valid_join_table_columns_check<target_type, source, typename table::owner_columns_type, typename table::inverse_columns_type>();
            }
        }
    } else {
        return false;
    }
}

template <typename source, typename relations_tuple>
struct db_relations_valid_helper;
template <typename source, typename... rels>
struct db_relations_valid_helper<source, std::tuple<rels...>> final {
    static constexpr bool value = (is_valid_db_relation<source, rels>() && ... && true);
};

template <ruvia_model model_type>
struct db_model_traits final {
    using basic = db_model_basic_traits<model_type>;
    using columns_helper = typename basic::columns_helper;
    using columns_type = typename basic::columns_type;
    using table_options_type = typename basic::table_options_type;
    using relations_type = typename basic::relations_type;

    static constexpr bool has_table = basic::has_table;
    static constexpr bool valid_columns = basic::valid_columns;
    static constexpr bool valid_relations = [] {
        if constexpr (basic::valid_basic) {
            return db_relations_valid_helper<model_type, relations_type>::value;
        } else {
            return false;
        }
    }();
    static constexpr bool valid_entity = basic::valid_basic && valid_relations;

    [[nodiscard]] static constexpr std::string_view table_name() noexcept
        requires has_table
    {
        return std::tuple_element_t<0, table_options_type>::name.view();
    }
};

template <typename model_type>
using db_model_columns_t = typename db_model_traits<std::remove_cvref_t<model_type>>::columns_type;

template <typename model_type>
using db_model_relations_t = typename db_model_traits<std::remove_cvref_t<model_type>>::relations_type;

template <typename model_type, fixed_string field_name>
[[nodiscard]] consteval std::size_t db_column_index() {
    constexpr auto index = descriptor_index<db_model_columns_t<model_type>, field_name>();
    static_assert(index < std::tuple_size_v<db_model_columns_t<model_type>>, "unknown database model column");
    return index;
}

template <typename model_type, fixed_string field_name>
[[nodiscard]] consteval std::string_view db_column_sql_name() {
    return std::tuple_element_t<db_column_index<model_type, field_name>(), db_model_columns_t<model_type>>::sql_name.view();
}

template <typename model_type, fixed_string field_name>
using db_field_value_type_t = typename std::tuple_element_t<db_column_index<model_type, field_name>(), db_model_columns_t<model_type>>::value_type;

template <fixed_string field_name, ruvia_model model_type>
[[nodiscard]] const auto& model_field_direct_value(const model_type& model) {
    constexpr auto index = descriptor_index<db_model_columns_t<model_type>, field_name>();
    return model_access::direct_value<index>(model);
}

template <std::size_t pos, std::size_t len, std::size_t n>
consteval fixed_string<len + 1> slice_fixed_string(const fixed_string<n>& source) noexcept {
    fixed_string<len + 1> result{};
    for (std::size_t i = 0; i < len; ++i) {
        result.value_[i] = source.value_[pos + i];
    }
    result.value_[len] = '\0';
    return result;
}

template <typename entity_type, fixed_string path>
consteval bool db_has_relation_path() {
    constexpr std::string_view sv = path.view();
    if constexpr (sv.empty() || sv.front() == '.' || sv.back() == '.') {
        return false;
    } else {
        using relations = db_model_relations_t<entity_type>;
        constexpr auto dot = sv.find('.');
        if constexpr (dot == std::string_view::npos) {
            return descriptor_index<relations, path>() < std::tuple_size_v<relations>;
        } else {
            constexpr fixed_string head = slice_fixed_string<0, dot>(path);
            constexpr auto idx = descriptor_index<relations, head>();
            if constexpr (idx >= std::tuple_size_v<relations>) {
                return false;
            } else {
                using rel_type = std::tuple_element_t<idx, relations>;
                using target_type = typename rel_type::target_entity_type;
                constexpr fixed_string tail = slice_fixed_string<dot + 1, sv.size() - dot - 1>(path);
                return db_has_relation_path<target_type, tail>();
            }
        }
    }
}

}  // namespace detail

// A RUVIA_MODEL with RUVIA_DB_TABLE(...) and valid SQL column types/options.
template <typename entity>
concept db_entity = ruvia_model<entity> && detail::db_model_traits<entity>::valid_entity;

// Any RUVIA_MODEL whose fields are valid SQL mapped values can serve as a SQL projection.
template <typename projection>
concept db_projection = ruvia_model<projection> && detail::db_model_traits<projection>::valid_columns;

template <db_entity entity_type>
[[nodiscard]] constexpr std::string_view db_table_name() noexcept {
    return detail::db_model_traits<entity_type>::table_name();
}

template <typename e_type, fixed_string field_name>
class db_field_reference {
    static_assert(db_entity<e_type>, "SQL field references require a RUVIA_MODEL with RUVIA_DB_TABLE(...)");
    static constexpr auto col_idx = detail::db_column_index<e_type, field_name>();
    using column_type = std::tuple_element_t<col_idx, detail::db_model_columns_t<e_type>>;
    using raw_value_type = typename column_type::value_type;
    static constexpr bool is_writable = detail::is_writable_db_column<column_type>();
    static constexpr bool is_numeric = detail::is_numeric_db_column<column_type>();
    static constexpr bool is_array = detail::is_db_array_v<raw_value_type>;

public:
    using entity_type = e_type;
    using in_value_type = detail::entity_in_value_type<raw_value_type>;

    constexpr db_field_reference() noexcept = default;
    explicit constexpr db_field_reference(borrowed_text alias) noexcept :
        alias_(alias) {}
    constexpr db_field_reference(const db_field_reference&) noexcept = default;
    constexpr db_field_reference(db_field_reference&&) noexcept = default;
    constexpr db_field_reference& operator=(const db_field_reference&) noexcept = default;
    constexpr db_field_reference& operator=(db_field_reference&&) noexcept = default;

    [[nodiscard]] static constexpr std::string_view name() noexcept {
        return column_type::sql_name.view();
    }
    [[nodiscard]] static constexpr std::string_view table_name() noexcept {
        return db_table_name<e_type>();
    }
    [[nodiscard]] constexpr std::string_view alias() const noexcept {
        return alias_;
    }
    [[nodiscard]] constexpr db_field_reference with_alias(borrowed_text alias) const noexcept {
        return db_field_reference(alias);
    }
    [[nodiscard]] db_expr to_expr() const {
        return db_expr(detail::db_owned_expression::make_static_column(column_type::sql_name.view(), db_table_name<e_type>(), alias_));
    }
    [[nodiscard]] operator db_expr() const {
        return to_expr();
    }
    [[nodiscard]] db_expr excluded() const noexcept {
        return db_expr(detail::db_owned_expression::make_static_excluded(column_type::sql_name.view()));
    }
    [[nodiscard]] db_order_term asc(db_nulls_order nulls = db_nulls_order::default_) const {
        return to_expr().asc(nulls);
    }
    [[nodiscard]] db_order_term desc(db_nulls_order nulls = db_nulls_order::default_) const {
        return to_expr().desc(nulls);
    }
    [[nodiscard]] db_expr operator-() const {
        return -to_expr();
    }
    [[nodiscard]] db_expr operator~() const {
        return ~to_expr();
    }

    template <db_parameter v_type>
    [[nodiscard]] db_predicate is_distinct_from(v_type&& value) const {
        return to_expr().is_distinct_from(std::forward<v_type>(value));
    }
    template <db_parameter v_type>
    [[nodiscard]] db_predicate is_not_distinct_from(v_type&& value) const {
        return to_expr().is_not_distinct_from(std::forward<v_type>(value));
    }
    [[nodiscard]] db_predicate is_distinct_from(const db_expr& rhs) const {
        return to_expr().is_distinct_from(rhs);
    }
    [[nodiscard]] db_predicate is_not_distinct_from(const db_expr& rhs) const {
        return to_expr().is_not_distinct_from(rhs);
    }

    [[nodiscard]] db_predicate like(std::string_view pattern) const {
        return to_expr().like(pattern);
    }
    [[nodiscard]] db_predicate not_like(std::string_view pattern) const {
        return to_expr().not_like(pattern);
    }
    template <db_parameter lower_type, db_parameter upper_type>
    [[nodiscard]] db_predicate between(lower_type&& lower, upper_type&& upper) const {
        return to_expr().between(std::forward<lower_type>(lower), std::forward<upper_type>(upper));
    }
    template <db_parameter lower_type, db_parameter upper_type>
    [[nodiscard]] db_predicate not_between(lower_type&& lower, upper_type&& upper) const {
        return to_expr().not_between(std::forward<lower_type>(lower), std::forward<upper_type>(upper));
    }
    [[nodiscard]] db_predicate is_null() const {
        return to_expr().is_null();
    }
    [[nodiscard]] db_predicate is_not_null() const {
        return to_expr().is_not_null();
    }
    [[nodiscard]] db_predicate is_true() const {
        return to_expr().is_true();
    }
    [[nodiscard]] db_predicate is_false() const {
        return to_expr().is_false();
    }
    [[nodiscard]] db_predicate is_not_true() const {
        return to_expr().is_not_true();
    }
    [[nodiscard]] db_predicate is_not_false() const {
        return to_expr().is_not_false();
    }

    [[nodiscard]] db_predicate in(argument_list<in_value_type> values) const
        requires(!is_array && db_parameter<const in_value_type&>)
    {
        return compare_list(detail::db_binary_op::in, values.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires(!is_array) && std::ranges::sized_range<range_type> &&
        (!std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, in_value_type>) &&
        db_parameter<const std::ranges::range_value_t<range_type>&>
    [[nodiscard]] db_predicate in(range_type&& values) const {
        using element_type = std::remove_cv_t<std::ranges::range_value_t<range_type>>;
        return compare_list(detail::db_binary_op::in, std::span<const element_type>(std::ranges::data(values), std::ranges::size(values)));
    }
    [[nodiscard]] db_predicate not_in(argument_list<in_value_type> values) const
        requires(!is_array && db_parameter<const in_value_type&>)
    {
        return compare_list(detail::db_binary_op::not_in, values.span());
    }
    template <std::ranges::contiguous_range range_type>
        requires(!is_array) && std::ranges::sized_range<range_type> &&
        (!std::same_as<std::remove_cv_t<std::ranges::range_value_t<range_type>>, in_value_type>) &&
        db_parameter<const std::ranges::range_value_t<range_type>&>
    [[nodiscard]] db_predicate not_in(range_type&& values) const {
        using element_type = std::remove_cv_t<std::ranges::range_value_t<range_type>>;
        return compare_list(detail::db_binary_op::not_in, std::span<const element_type>(std::ranges::data(values), std::ranges::size(values)));
    }
    [[nodiscard]] db_predicate in(const db_query& subquery) const {
        return compare_subquery(detail::db_binary_op::in, subquery);
    }
    [[nodiscard]] db_predicate not_in(const db_query& subquery) const {
        return compare_subquery(detail::db_binary_op::not_in, subquery);
    }
    template <typename subquery_type>
        requires requires(const subquery_type& s) {
            { s.subquery() } -> std::same_as<db_expr>;
        }
    [[nodiscard]] db_predicate in(const subquery_type& subquery) const {
        return to_expr().compare_expr(detail::db_binary_op::in, subquery.subquery());
    }
    template <typename subquery_type>
        requires requires(const subquery_type& s) {
            { s.subquery() } -> std::same_as<db_expr>;
        }
    [[nodiscard]] db_predicate not_in(const subquery_type& subquery) const {
        return to_expr().compare_expr(detail::db_binary_op::not_in, subquery.subquery());
    }

    [[nodiscard]] db_selection select() const {
        return as(column_type::sql_name.view());
    }
    [[nodiscard]] db_selection as(borrowed_text alias_name) const {
        return to_expr().as(alias_name);
    }
    template <db_parameter v_type>
    [[nodiscard]] db_selection coalesce(v_type&& fallback, borrowed_text alias_name = column_type::sql_name.view()) const {
        return db_expr::coalesce({to_expr(), db_expr::value(std::forward<v_type>(fallback))}).as(alias_name);
    }
    [[nodiscard]] db_selection coalesce_text(std::string_view fallback = {}, borrowed_text alias_name = column_type::sql_name.view()) const {
        auto col_expr = to_expr();
        if constexpr (column_type::data_type != db_data_type::text && column_type::data_type != db_data_type::varchar && column_type::data_type != db_data_type::char_) {
            col_expr = col_expr.cast(db_data_type::text);
        }
        return db_expr::coalesce({col_expr, db_expr::value(fallback)}).as(alias_name);
    }

    template <db_parameter v_type>
        requires(is_writable && (!std::same_as<std::remove_cvref_t<v_type>, std::nullptr_t> || column_type::options.nullable_))
    [[nodiscard]] db_assignment set(v_type&& value) const {
        return db_assignment{column_type::sql_name.view(), db_expr::value(std::forward<v_type>(value))};
    }
    [[nodiscard]] db_assignment set(const db_expr& value) const
        requires is_writable
    {
        if (value.empty()) {
            throw std::invalid_argument("cannot assign an empty database expression");
        }
        return db_assignment{column_type::sql_name.view(), value};
    }
    [[nodiscard]] db_assignment set_null() const
        requires(is_writable && column_type::options.nullable_)
    {
        return db_assignment{column_type::sql_name.view(), db_expr::null()};
    }
    [[nodiscard]] db_assignment set_null_if_empty(std::string_view value) const
        requires(is_writable && column_type::options.nullable_)
    {
        auto expr = db_expr::null_if(db_expr::value(value), db_expr::value(std::string_view{}));
        if constexpr (!column_type::options.enum_name_.view().empty()) {
            expr = expr.cast({.custom_name_ = column_type::options.enum_name_.view()});
        } else if constexpr (column_type::data_type != db_data_type::inferred && column_type::data_type != db_data_type::text && column_type::data_type != db_data_type::varchar && column_type::data_type != db_data_type::char_) {
            expr = expr.cast({.data_type_ = column_type::data_type, .length_ = column_type::options.length_, .precision_ = column_type::options.precision_, .scale_ = column_type::options.scale_});
        }
        return db_assignment{column_type::sql_name.view(), std::move(expr)};
    }
    [[nodiscard]] db_assignment set_default() const
        requires is_writable
    {
        return db_assignment{column_type::sql_name.view(), db_expr::default_value()};
    }
    [[nodiscard]] db_assignment set_now() const
        requires is_writable
    {
        return db_assignment{column_type::sql_name.view(), db_expr::now()};
    }
    [[nodiscard]] db_assignment set_excluded() const
        requires is_writable
    {
        return db_assignment{column_type::sql_name.view(), excluded()};
    }
    template <typename number_type = std::int64_t>
        requires(is_writable && is_numeric && (std::integral<number_type> || std::floating_point<number_type>) && !std::same_as<number_type, bool>)
    [[nodiscard]] db_assignment increment(number_type value = number_type{1}) const {
        return db_assignment{column_type::sql_name.view(), to_expr() + value};
    }
    template <typename number_type = std::int64_t>
        requires(is_writable && is_numeric && (std::integral<number_type> || std::floating_point<number_type>) && !std::same_as<number_type, bool>)
    [[nodiscard]] db_assignment decrement(number_type value = number_type{1}) const {
        return db_assignment{column_type::sql_name.view(), to_expr() - value};
    }

private:
    template <typename, fixed_string>
    friend class pg_field_reference;

    template <typename t_type>
    [[nodiscard]] db_predicate compare_list(detail::db_binary_op op, std::span<const t_type> values) const {
        return db_predicate(detail::db_owned_expression::make_in_list(to_expr().owned(), op, values));
    }
    [[nodiscard]] db_predicate compare_subquery(detail::db_binary_op op, const db_query& subquery) const {
        return db_predicate(detail::db_owned_expression::make_in_subquery(to_expr().owned(), op, subquery));
    }

    borrowed_text alias_{};
};

namespace detail {
template <typename e_type, fixed_string field_name>
inline constexpr bool is_db_field_reference_v<db_field_reference<e_type, field_name>> = true;
}  // namespace detail

template <typename e_type, fixed_string relation_path>
class db_relation_reference final {
    static_assert(db_entity<e_type>, "SQL relation references require a DB entity");
    static_assert(detail::db_has_relation_path<e_type, relation_path>(), "unknown database entity relation");

public:
    using entity_type = e_type;

    constexpr db_relation_reference() noexcept = default;

    [[nodiscard]] static constexpr std::string_view path() noexcept {
        return relation_path.view();
    }
};

template <db_entity entity_type, fixed_string field_name>
[[nodiscard]] constexpr db_field_reference<entity_type, field_name> db_column(borrowed_text alias = {}) noexcept {
    return db_field_reference<entity_type, field_name>(alias);
}

template <db_entity entity_type, fixed_string relation_path>
[[nodiscard]] consteval db_relation_reference<entity_type, relation_path> db_relation() noexcept {
    return db_relation_reference<entity_type, relation_path>{};
}

namespace detail {

// A projection declares column names and NULL policy once. Only the text
// representation changes when a result is visited rather than materialized.
template <typename column>
struct borrowed_db_column final {
    static constexpr auto name = column::name;
    static constexpr auto sql_name = column::sql_name;
    static constexpr auto options = column::options;
    using value_type = entity_in_value_type<typename column::value_type>;
};

template <typename... columns>
class borrowed_tuple_row final {
    static constexpr std::size_t column_count = sizeof...(columns);
    using columns_tuple = std::tuple<columns...>;
    using values_tuple = std::tuple<std::optional<typename columns::value_type>...>;

    template <fixed_string name>
    static consteval std::size_t column_index() {
        constexpr auto index = descriptor_index<columns_tuple, name>();
        static_assert(index < column_count, "unknown projection column");
        return index;
    }

    template <fixed_string name>
    using field_value_type = typename std::tuple_element_t<column_index<name>(), columns_tuple>::value_type;

public:
    using columns_type = columns_tuple;

    borrowed_tuple_row() = default;
    borrowed_tuple_row(const borrowed_tuple_row&) = delete;
    borrowed_tuple_row& operator=(const borrowed_tuple_row&) = delete;

    template <fixed_string name>
    [[nodiscard]] bool is_present() const noexcept {
        return present_[column_index<name>()];
    }

    template <fixed_string name>
    [[nodiscard]] bool is_null() const noexcept {
        return null_[column_index<name>()];
    }

    template <fixed_string name>
    [[nodiscard]] bool has_value() const noexcept {
        return std::get<column_index<name>()>(values_).has_value();
    }

    template <fixed_string name>
    [[nodiscard]] const field_value_type<name>& get() const& RUVIA_LIFETIMEBOUND {
        constexpr auto idx = column_index<name>();
        const auto& slot = std::get<idx>(values_);
        if (!present_[idx]) {
            throw std::logic_error("projection column is not loaded");
        }
        if (null_[idx] || !slot.has_value()) {
            throw std::logic_error("projection column is null");
        }
        return *slot;
    }
    template <fixed_string name>
    const field_value_type<name>& get() const&& = delete;

    template <fixed_string name>
    [[nodiscard]] const field_value_type<name>* try_get() const& noexcept RUVIA_LIFETIMEBOUND {
        const auto& slot = std::get<column_index<name>()>(values_);
        return slot.has_value() ? std::addressof(*slot) : nullptr;
    }
    template <fixed_string name>
    const field_value_type<name>* try_get() const&& = delete;

    template <fixed_string name>
    void set(field_value_type<name> value) {
        constexpr auto idx = column_index<name>();
        std::get<idx>(values_).emplace(std::move(value));
        present_[idx] = true;
        null_[idx] = false;
    }

    template <fixed_string name>
    void set_null() noexcept
        requires(std::tuple_element_t<column_index<name>(), columns_tuple>::options.nullable_)
    {
        constexpr auto idx = column_index<name>();
        std::get<idx>(values_).reset();
        present_[idx] = true;
        null_[idx] = true;
    }

private:
    values_tuple values_{};
    std::bitset<column_count> present_{};
    std::bitset<column_count> null_{};
};

template <typename columns>
struct borrowed_projection_storage;

template <typename... columns>
    requires((text_scalar<typename columns::value_type> && !std::same_as<typename columns::value_type, std::vector<std::byte>> &&
                 !std::same_as<typename columns::value_type, long double>) &&
        ...)
struct borrowed_projection_storage<std::tuple<columns...>> final {
    using type = borrowed_tuple_row<borrowed_db_column<columns>...>;
};

template <typename projection_type>
using borrowed_projection_storage_t = typename borrowed_projection_storage<db_model_columns_t<projection_type>>::type;

}  // namespace detail

// No clone(), get_or(), move or mutation can escape the synchronous callback.
template <db_projection projection_type>
    requires requires { typename detail::borrowed_projection_storage_t<projection_type>; }
class db_projection_view<projection_type> final {
    using storage_type = detail::borrowed_projection_storage_t<projection_type>;
    friend class db_rows;

    db_projection_view() = default;

public:
    using columns_type = typename storage_type::columns_type;

    db_projection_view(const db_projection_view&) = delete;
    db_projection_view& operator=(const db_projection_view&) = delete;

    template <fixed_string name>
    [[nodiscard]] bool is_present() const noexcept {
        return storage_.template is_present<name>();
    }

    template <fixed_string name>
    [[nodiscard]] bool is_null() const noexcept {
        return storage_.template is_null<name>();
    }

    template <fixed_string name>
    [[nodiscard]] bool has_value() const noexcept {
        return storage_.template has_value<name>();
    }

    template <fixed_string name>
    [[nodiscard]] const auto& get() const& RUVIA_LIFETIMEBOUND {
        return storage_.template get<name>();
    }
    template <fixed_string name>
    const auto& get() const&& = delete;

    template <fixed_string name>
    [[nodiscard]] const auto* try_get() const& noexcept RUVIA_LIFETIMEBOUND {
        return storage_.template try_get<name>();
    }
    template <fixed_string name>
    const auto* try_get() const&& = delete;

private:
    storage_type storage_;
};

#define RUVIA_DB_TABLE(table) ::ruvia::db_table_option<::ruvia::fixed_string{table}>
#define RUVIA_DB_COLUMN(name) ::ruvia::db_column_name_option<::ruvia::fixed_string{name}>
#define RUVIA_DB_IDENTITY ::ruvia::db_column_identity_option
#define RUVIA_DB_CREATED_AT ::ruvia::db_column_create_date_option
#define RUVIA_DB_UPDATED_AT ::ruvia::db_column_update_date_option
#define RUVIA_DB_DELETED_AT ::ruvia::db_column_delete_date_option
#define RUVIA_DB_VERSION ::ruvia::db_column_version_option
#define RUVIA_DB_TYPE(data_type) ::ruvia::db_column_data_type_option<data_type>
#define RUVIA_DB_LENGTH(len) ::ruvia::db_column_length_option<len>
#define RUVIA_DB_PRECISION(...) ::ruvia::db_column_precision_option<__VA_ARGS__>
#define RUVIA_DB_ENUM(name) ::ruvia::db_column_enum_option<::ruvia::fixed_string{name}>
#define RUVIA_DB_DEFAULT(expr) ::ruvia::db_column_default_option<::ruvia::fixed_string{expr}>
#define RUVIA_DB_GENERATED(kind, ...) ::ruvia::db_column_generated_option<kind __VA_OPT__(, ::ruvia::fixed_string{__VA_ARGS__})>

#define RUVIA_DB_JOIN_COLUMN(local, referenced) ::ruvia::db_join_column<::ruvia::fixed_string{#local}, ::ruvia::fixed_string{#referenced}>
#define RUVIA_DB_JOIN_COLUMNS(...) ::ruvia::db_join_columns<__VA_ARGS__>
#define RUVIA_DB_INVERSE(name) ::ruvia::db_inverse<::ruvia::fixed_string{#name}>
#define RUVIA_DB_JOIN_TABLE(table, owner_columns_type, inverse_columns_type) ::ruvia::db_join_table<::ruvia::fixed_string{table}, owner_columns_type, inverse_columns_type>
#define RUVIA_DB_MANY_TO_ONE(name, target, ...) ::ruvia::db_many_to_one<::ruvia::fixed_string{#name}, target __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_DB_ONE_TO_ONE(name, target, ...) ::ruvia::db_one_to_one<::ruvia::fixed_string{#name}, target __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_DB_ONE_TO_MANY(name, target, inverse) ::ruvia::db_one_to_many<::ruvia::fixed_string{#name}, target, ::ruvia::fixed_string{#inverse}>
#define RUVIA_DB_MANY_TO_MANY(name, target, mapping_type) ::ruvia::db_many_to_many<::ruvia::fixed_string{#name}, target, mapping_type>

}  // namespace ruvia

namespace ruvia::detail {

template <typename entity_type, fixed_string name>
struct db_relation_named final {
    using relations_type = db_model_relations_t<entity_type>;
    static constexpr auto index = descriptor_index<relations_type, name>();
    static_assert(index < std::tuple_size_v<relations_type>, "unknown inverse database relation");
    using type = std::tuple_element_t<index, relations_type>;
};

template <typename tuple_type>
struct reverse_db_join_columns;
template <typename... columns_type>
struct reverse_db_join_columns<std::tuple<columns_type...>> final {
    using type = std::tuple<db_join_column<columns_type::referenced, columns_type::local>...>;
};

template <typename relation_type>
consteval db_relation_kind db_relation_mapping_kind() noexcept {
    return relation_type::kind == db_relation_kind::one_to_one && relation_type::is_owning ? db_relation_kind::many_to_one : relation_type::kind;
}

template <typename source, typename relation_type, db_relation_kind kind = db_relation_mapping_kind<relation_type>(), bool owning = relation_type::is_owning>
struct db_relation_mapping;

template <typename source, typename relation_type>
struct db_relation_mapping<source, relation_type, db_relation_kind::many_to_one, true> {
    static constexpr bool through_join_table = false;
    using join_columns_type = typename relation_type::join_columns_type;
};

template <typename source, typename relation_type>
struct db_relation_mapping<source, relation_type, db_relation_kind::one_to_many, false> {
    using inverse_type = typename db_relation_named<typename relation_type::target_entity_type, relation_type::inverse_name>::type;
    static_assert(inverse_type::kind == db_relation_kind::many_to_one && inverse_type::is_owning, "one-to-many must refer to an owning many-to-one relation");
    static_assert(std::is_same_v<typename inverse_type::target_entity_type, source>, "inverse database relation must target its source entity");
    static constexpr bool through_join_table = false;
    using join_columns_type = typename reverse_db_join_columns<typename inverse_type::join_columns_type>::type;
};

template <typename source, typename relation_type>
struct db_relation_mapping<source, relation_type, db_relation_kind::one_to_one, false> {
    using inverse_type = typename db_relation_named<typename relation_type::target_entity_type, relation_type::inverse_name>::type;
    static_assert(inverse_type::kind == db_relation_kind::one_to_one && inverse_type::is_owning, "inverse one-to-one must refer to an owning one-to-one relation");
    static_assert(std::is_same_v<typename inverse_type::target_entity_type, source>, "inverse database relation must target its source entity");
    static constexpr bool through_join_table = false;
    using join_columns_type = typename reverse_db_join_columns<typename inverse_type::join_columns_type>::type;
};

template <typename source, typename relation_type>
struct db_relation_mapping<source, relation_type, db_relation_kind::many_to_many, true> {
    static constexpr bool through_join_table = true;
    using table = typename relation_type::join_table_type;
    using source_columns_type = typename table::owner_columns_type;
    using target_columns_type = typename table::inverse_columns_type;
    static constexpr std::string_view table_name() noexcept {
        return table::name.view();
    }
};

template <typename source, typename relation_type>
struct db_relation_mapping<source, relation_type, db_relation_kind::many_to_many, false> {
    using inverse_type = typename db_relation_named<typename relation_type::target_entity_type, relation_type::inverse_name>::type;
    static_assert(inverse_type::kind == db_relation_kind::many_to_many && inverse_type::is_owning, "inverse many-to-many must refer to an owning many-to-many relation");
    static_assert(std::is_same_v<typename inverse_type::target_entity_type, source>, "inverse database relation must target its source entity");
    static constexpr bool through_join_table = true;
    using table = typename inverse_type::join_table_type;
    using source_columns_type = typename table::inverse_columns_type;
    using target_columns_type = typename table::owner_columns_type;
    static constexpr std::string_view table_name() noexcept {
        return table::name.view();
    }
};

template <typename columns_type>
consteval bool unique_db_join_columns() {
    constexpr auto count = std::tuple_size_v<columns_type>;
    std::array<std::string_view, count> local{}, referenced{};
    for_each_descriptor<columns_type>([&]<typename column_type, std::size_t i> {
        local[i] = column_type::local.view();
        referenced[i] = column_type::referenced.view();
    });
    for (std::size_t i = 0; i < count; ++i) {
        if (local[i].empty() || referenced[i].empty()) {
            return false;
        }
        for (std::size_t j = i + 1; j < count; ++j) {
            if (local[i] == local[j] || referenced[i] == referenced[j]) {
                return false;
            }
        }
    }
    return true;
}

template <typename source, typename relation_type>
constexpr void validate_db_relation() {
    using target_type = typename relation_type::target_entity_type;
    using mapping_type = db_relation_mapping<source, relation_type>;
    if constexpr (mapping_type::through_join_table) {
        using owner = typename mapping_type::source_columns_type;
        using other_type = typename mapping_type::target_columns_type;
        static_assert(std::tuple_size_v<owner> > 0 && std::tuple_size_v<other_type> > 0, "a join table requires both owner and inverse columns");
        static_assert(unique_db_join_columns<owner>() && unique_db_join_columns<other_type>(), "join table column mappings must be nonempty and unique");
        static_assert([] {
            bool unique = true;
            for_each_descriptor<owner>([&]<typename left_type, std::size_t> {
                for_each_descriptor<other_type>([&]<typename right_type, std::size_t> {
                    unique &= left_type::local.view() != right_type::local.view();
                });
            });
            return unique;
        }(), "join table owner and inverse columns must have distinct names");
        for_each_descriptor<owner>([]<typename column_type, std::size_t> {
            (void)db_column_index<source, column_type::referenced>();
        });
        for_each_descriptor<other_type>([]<typename column_type, std::size_t> {
            (void)db_column_index<target_type, column_type::referenced>();
        });
    } else {
        using columns_type = typename mapping_type::join_columns_type;
        static_assert(std::tuple_size_v<columns_type> > 0, "a database relation requires join columns");
        static_assert(unique_db_join_columns<columns_type>(), "database relation column mappings must be nonempty and unique");
        for_each_descriptor<columns_type>([]<typename column_type, std::size_t> {
            (void)db_column_index<source, column_type::local>();
            (void)db_column_index<target_type, column_type::referenced>();
        });
    }
}

template <typename entity_type>
consteval std::size_t db_primary_key_count() {
    std::size_t count = 0;
    for_each_descriptor<db_model_columns_t<entity_type>>([&]<typename column_type, std::size_t> {
        count += column_type::options.primary_key_ ? 1 : 0;
    });
    return count;
}

template <typename entity_type>
consteval auto db_primary_key_columns() {
    std::array<std::string_view, db_primary_key_count<entity_type>()> result_value{};
    std::size_t i = 0;
    for_each_descriptor<db_model_columns_t<entity_type>>([&]<typename column_type, std::size_t> {
        if constexpr (column_type::options.primary_key_) {
            result_value[i++] = column_type::sql_name.view();
        }
    });
    return result_value;
}

template <typename entity_type>
consteval std::string_view delete_date_column() noexcept {
    std::string_view result{};
    for_each_descriptor<db_model_columns_t<entity_type>>([&]<typename c_type, std::size_t> {
        if constexpr (c_type::options.delete_date_) {
            result = c_type::sql_name.view();
        }
    });
    return result;
}

template <typename entity_type>
consteval std::string_view update_date_column() noexcept {
    std::string_view result{};
    for_each_descriptor<db_model_columns_t<entity_type>>([&]<typename c_type, std::size_t> {
        if constexpr (c_type::options.update_date_) {
            result = c_type::sql_name.view();
        }
    });
    return result;
}

template <typename entity_type>
consteval std::string_view version_column() noexcept {
    std::string_view result{};
    for_each_descriptor<db_model_columns_t<entity_type>>([&]<typename c_type, std::size_t> {
        if constexpr (c_type::options.version_) {
            result = c_type::sql_name.view();
        }
    });
    return result;
}

// Runtime column names resolve against one descriptor table per entity.
struct db_column_info final {
    std::string_view name_;
    bool writable_{false};
    bool nullable_{false};
    bool numeric_{false};
    bool primary_key_{false};
    bool conflict_updatable_{false};
};

template <typename e_type>
inline constexpr auto db_entity_columns = []<typename... columns_type>(std::tuple<columns_type...>*) {
    return std::array<db_column_info, sizeof...(columns_type)>{
        db_column_info{
            columns_type::sql_name.view(),
            is_writable_db_column<columns_type>(),
            columns_type::options.nullable_,
            is_numeric_db_column<columns_type>(),
            columns_type::options.primary_key_,
            is_conflict_updatable_db_column<columns_type>(),
        }...
    };
}(static_cast<db_model_columns_t<e_type>*>(nullptr));

template <typename e_type>
inline constexpr auto db_entity_primary_keys = db_primary_key_columns<e_type>();

struct db_entity_runtime_meta final {
    std::string_view table_name_{};
    std::string_view unqualified_table_name_{};
    std::span<const db_column_info> columns_{};
    std::span<const std::string_view> primary_keys_{};
    std::string_view delete_date_column_{};
    std::string_view update_date_column_{};
    std::string_view version_column_{};
};

template <typename e_type>
inline constexpr db_entity_runtime_meta db_entity_meta{
    .table_name_ = db_table_name<e_type>(),
    .unqualified_table_name_ = unqualified_db_name(db_table_name<e_type>()),
    .columns_ = std::tuple_size_v<db_model_columns_t<e_type>> == 0
        ? std::span<const db_column_info>{}
        : std::span<const db_column_info>(db_entity_columns<e_type>),
    .primary_keys_ = db_primary_key_count<e_type>() == 0
        ? std::span<const std::string_view>{}
        : std::span<const std::string_view>(db_entity_primary_keys<e_type>),
    .delete_date_column_ = delete_date_column<e_type>(),
    .update_date_column_ = update_date_column<e_type>(),
    .version_column_ = version_column<e_type>(),
};

}  // namespace ruvia::detail

#endif  // RUVIA_ENABLE_DATABASE
