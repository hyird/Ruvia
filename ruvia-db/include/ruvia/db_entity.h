#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <array>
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
#include "ruvia/db_executor.h"
#include "ruvia/db_query.h"
#include "ruvia/entity_storage.h"
#include "ruvia/fixed_string.h"
#include "ruvia/model_value.h"

namespace ruvia {

enum class db_relation_kind : unsigned char { one_to_one,
    many_to_one,
    one_to_many,
    many_to_many };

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

template <typename... relations_type>
struct db_relation_pack final {};

enum class db_generated_type : unsigned char { none,
    stored,
    virtual_ };

template <typename enum_name_type = fixed_string<1>, typename default_expression_type = fixed_string<1>>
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
    enum_name_type enum_name_{""};
    default_expression_type default_expression_{""};
    constexpr bool operator==(const db_column_options&) const = default;
};

namespace detail {

template <typename t_type>
struct db_entity_type_traits {
    using value_type = t_type;
    static constexpr db_data_type data_type = db_data_type::inferred;
};
template <>
struct db_entity_type_traits<bool> {
    using value_type = bool;
    static constexpr db_data_type data_type = db_data_type::boolean;
};
template <>
struct db_entity_type_traits<std::int8_t> {
    using value_type = std::int8_t;
    static constexpr db_data_type data_type = db_data_type::small_int;
};
template <>
struct db_entity_type_traits<std::uint8_t> {
    using value_type = std::uint8_t;
    static constexpr db_data_type data_type = db_data_type::small_int;
};
template <>
struct db_entity_type_traits<std::int16_t> {
    using value_type = std::int16_t;
    static constexpr db_data_type data_type = db_data_type::small_int;
};
template <>
struct db_entity_type_traits<std::uint16_t> {
    using value_type = std::uint16_t;
    static constexpr db_data_type data_type = db_data_type::integer;
};
template <>
struct db_entity_type_traits<std::int32_t> {
    using value_type = std::int32_t;
    static constexpr db_data_type data_type = db_data_type::integer;
};
template <>
struct db_entity_type_traits<std::uint32_t> {
    using value_type = std::uint32_t;
    static constexpr db_data_type data_type = db_data_type::big_int;
};
template <>
struct db_entity_type_traits<std::int64_t> {
    using value_type = std::int64_t;
    static constexpr db_data_type data_type = db_data_type::big_int;
};
template <>
struct db_entity_type_traits<std::uint64_t> {
    using value_type = std::uint64_t;
    static constexpr db_data_type data_type = db_data_type::numeric;
};
template <>
struct db_entity_type_traits<float> {
    using value_type = float;
    static constexpr db_data_type data_type = db_data_type::real;
};
template <>
struct db_entity_type_traits<double> {
    using value_type = double;
    static constexpr db_data_type data_type = db_data_type::double_;
};
template <>
struct db_entity_type_traits<std::string> {
    using value_type = std::string;
    static constexpr db_data_type data_type = db_data_type::text;
};
template <>
struct db_entity_type_traits<model_string> {
    using value_type = model_string;
    static constexpr db_data_type data_type = db_data_type::text;
};
template <>
struct db_entity_type_traits<model_bytes> {
    using value_type = model_bytes;
    static constexpr db_data_type data_type = db_data_type::bytea;
};
template <>
struct db_entity_type_traits<uuid> {
    using value_type = uuid;
    static constexpr db_data_type data_type = db_data_type::uuid;
};
template <>
struct db_entity_type_traits<decimal> {
    using value_type = decimal;
    static constexpr db_data_type data_type = db_data_type::numeric;
};
template <>
struct db_entity_type_traits<civil_date> {
    using value_type = civil_date;
    static constexpr db_data_type data_type = db_data_type::date;
};
template <>
struct db_entity_type_traits<utc_seconds> {
    using value_type = utc_seconds;
    static constexpr db_data_type data_type = db_data_type::timestamp_tz;
};
template <>
struct db_entity_type_traits<utc_milliseconds> {
    using value_type = utc_milliseconds;
    static constexpr db_data_type data_type = db_data_type::timestamp_tz;
};
template <>
struct db_entity_type_traits<utc_microseconds> {
    using value_type = utc_microseconds;
    static constexpr db_data_type data_type = db_data_type::timestamp_tz;
};
template <typename enum_type>
    requires enum_model<enum_type>
struct db_entity_type_traits<enum_type> {
    using value_type = enum_type;
    static constexpr db_data_type data_type = db_data_type::text;
};
template <typename t_type>
struct db_entity_type_traits<std::optional<t_type>> {
    using value_type = typename db_entity_type_traits<t_type>::value_type;
    static constexpr db_data_type data_type = db_entity_type_traits<t_type>::data_type;
};
template <typename t_type>
struct db_entity_type_traits<std::vector<t_type>> {
    using value_type = std::vector<t_type>;
    static constexpr db_data_type data_type = db_data_type::array;
};

// Column descriptor predicates shared by typed field references and the
// repository builders so both agree on which columns accept writes and
// arithmetic updates.
template <typename c_type>
consteval bool is_writable_db_column() noexcept {
    return c_type::options.generated_type_ == db_generated_type::none && !c_type::options.read_only_;
}
// Columns a conflict update writes from EXCLUDED when the caller names none.
template <typename c_type>
consteval bool is_conflict_updatable_db_column() noexcept {
    return !c_type::options.primary_key_ && !c_type::options.identity_ && is_writable_db_column<c_type>();
}
template <typename c_type>
consteval bool is_numeric_db_column() noexcept {
    return !is_std_vector<typename c_type::value_type>::value && (c_type::data_type == db_data_type::small_int || c_type::data_type == db_data_type::integer || c_type::data_type == db_data_type::big_int || c_type::data_type == db_data_type::numeric || c_type::data_type == db_data_type::real || c_type::data_type == db_data_type::double_);
}
consteval bool is_integer_db_data_type(db_data_type type) noexcept {
    return type == db_data_type::small_int || type == db_data_type::integer || type == db_data_type::big_int;
}

// Every rule here depends only on the descriptor, so a malformed column is
// rejected where it is declared instead of when a schema compiles it; the
// repository relies on these invariants (for example, the soft-delete filter
// requires a writable delete_date_ column).
template <typename t_type>
consteval bool valid_db_column_options(const auto& options) noexcept {
    const auto data_type = options.data_type_ == db_data_type::inferred ? db_entity_type_traits<t_type>::data_type : options.data_type_;
    const bool integer = !is_std_vector<t_type>::value && is_integer_db_data_type(data_type);
    const bool computed = options.generated_type_ != db_generated_type::none;
    const bool writable = !computed && !options.read_only_;
    const int lifecycle_flags = int{options.create_date_} + int{options.update_date_} + int{options.delete_date_} + int{options.version_};
    // create_date_ only selects a schema default; the repository writes the other three.
    const bool repository_stamped = options.update_date_ || options.delete_date_ || options.version_;
    return !(options.identity_ && computed) && !(options.read_only_ && (options.identity_ || computed)) && (options.enum_name_.view().empty() || options.data_type_ == db_data_type::inferred || options.data_type_ == db_data_type::array) && (!options.identity_ || (integer && !options.nullable_)) && (!options.version_ || (integer && !options.nullable_)) && (!options.primary_key_ || (!options.nullable_ && !options.delete_date_)) && lifecycle_flags <= 1 && (!repository_stamped || writable);
}

// Table names may be schema-qualified; generated aliases and constraint names
// use the unqualified table name.
constexpr std::string_view unqualified_db_name(std::string_view name) noexcept {
    const auto dot = name.rfind('.');
    return dot == std::string_view::npos ? name : name.substr(dot + 1);
}

template <typename t_type, bool collection = false>
struct db_relation_slot final {
    enum class state_type : unsigned char { unset,
        null,
        value };
    using stored_type = std::conditional_t<collection, entity_rows<t_type>, t_type>;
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
    [[nodiscard]] db_relation_slot clone() const {
        db_relation_slot copy;
        if (state_ == state_type::value && value_ != nullptr) {
            copy.value_ = std::make_unique<stored_type>(value_->clone());
        }
        copy.state_ = state_;
        return copy;
    }
    state_type state_{state_type::unset};
    pointer value_;
    void reset() noexcept {
        value_.reset();
        state_ = state_type::unset;
    }
};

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
template <template <typename> class predicate_type, typename... ts_type>
using tuple_filter_t = typename tuple_filter<predicate_type, ts_type...>::type;

template <typename t_type>
struct is_db_relation_pack : std::false_type {};
template <typename... relations_type>
struct is_db_relation_pack<::ruvia::db_relation_pack<relations_type...>> : std::true_type {};

template <typename... members_type>
struct flatten_db_members;
template <>
struct flatten_db_members<> {
    using type = std::tuple<>;
};
template <typename head_type, typename... tail_type>
struct flatten_db_members<head_type, tail_type...> {
    using tail = typename flatten_db_members<tail_type...>::type;
    using type = decltype(std::tuple_cat(std::declval<std::tuple<head_type>>(), std::declval<tail>()));
};
template <typename... relations_type, typename... tail_type>
struct flatten_db_members<::ruvia::db_relation_pack<relations_type...>, tail_type...> {
    using tail = typename flatten_db_members<tail_type...>::type;
    using type = decltype(std::tuple_cat(std::declval<std::tuple<relations_type...>>(), std::declval<tail>()));
};

template <typename tuple_type>
consteval bool unique_entity_tuple_members() {
    return []<std::size_t... i>(std::index_sequence<i...>) consteval {
        return unique_entity_columns<std::tuple_element_t<i, tuple_type>...>();
    }(std::make_index_sequence<std::tuple_size_v<tuple_type>>{});
}

template <typename tuple_type, template <typename> class predicate_type>
consteval bool all_tuple_members() {
    return []<std::size_t... i>(std::index_sequence<i...>) consteval {
        return (predicate_type<std::tuple_element_t<i, tuple_type>>::value && ...);
    }(std::make_index_sequence<std::tuple_size_v<tuple_type>>{});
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
        constexpr auto dot = sv.find('.');
        if constexpr (dot == std::string_view::npos) {
            return detail::descriptor_index<typename entity_type::relations_type, path>() <
                std::tuple_size_v<typename entity_type::relations_type>;
        } else {
            constexpr fixed_string head = slice_fixed_string<0, dot>(path);
            constexpr auto idx = detail::descriptor_index<typename entity_type::relations_type, head>();
            if constexpr (idx >= std::tuple_size_v<typename entity_type::relations_type>) {
                return false;
            } else {
                using rel_type = std::tuple_element_t<idx, typename entity_type::relations_type>;
                using target_type = typename rel_type::target_entity_type;
                constexpr fixed_string tail = slice_fixed_string<dot + 1, sv.size() - dot - 1>(path);
                return db_has_relation_path<target_type, tail>();
            }
        }
    }
}

}  // namespace detail

template <db_mapped_value t_type>
[[nodiscard]] consteval bool valid_db_column_options(const auto& options) noexcept {
    return detail::valid_db_column_options<t_type>(options);
}

// Columns and projections require db_mapped_value: all text is owned.
// PostgreSQL arrays use std::vector of owning scalar or optional elements.
// Decoding retains one-dimensional element order and discards the lower bound;
// multidimensional arrays are rejected with conversion_error.
template <fixed_string field_name, db_mapped_value t_type, db_column_options options_type = db_column_options{}>
struct db_column final {
    static_assert(!detail::is_optional<t_type>::value, "use nullable column options and set_null for entity fields; optional is only for array elements");
    static constexpr auto name = field_name;
    using value_type = t_type;
    static constexpr db_data_type data_type = options_type.data_type_ == db_data_type::inferred ? detail::db_entity_type_traits<t_type>::data_type : options_type.data_type_;
    static_assert(!(options_type.identity_ && options_type.generated_type_ != db_generated_type::none), "db_column cannot combine identity_ with generated_type_");
    static_assert(!(options_type.read_only_ && (options_type.identity_ || options_type.generated_type_ != db_generated_type::none)), "db_column read_only_ cannot be combined with identity_ or generated_type_");
    static_assert(options_type.enum_name_.view().empty() || options_type.data_type_ == db_data_type::inferred || options_type.data_type_ == db_data_type::array, "db_column enum_name_ cannot override an explicit non-array data_type_");
    static_assert(!options_type.identity_ || (!detail::is_std_vector<t_type>::value && detail::is_integer_db_data_type(data_type) && !options_type.nullable_), "db_column identity_ requires a non-null integer column");
    static_assert(!options_type.version_ || (!detail::is_std_vector<t_type>::value && detail::is_integer_db_data_type(data_type) && !options_type.nullable_), "db_column version_ requires a non-null integer column");
    static_assert(!options_type.primary_key_ || (!options_type.nullable_ && !options_type.delete_date_), "db_column primary_key_ cannot be nullable_ or delete_date_");
    static_assert((int{options_type.create_date_} + int{options_type.update_date_} + int{options_type.delete_date_} + int{options_type.version_}) <= 1, "db_column may declare at most one lifecycle role (create_date_, update_date_, delete_date_, or version_)");
    static_assert(!(options_type.update_date_ || options_type.delete_date_ || options_type.version_) || (options_type.generated_type_ == db_generated_type::none && !options_type.read_only_), "db_column update_date_, delete_date_, and version_ require a writable column");
    static consteval auto normalize_options(auto opts) noexcept {
        if (opts.delete_date_) {
            opts.nullable_ = true;
        }
        return opts;
    }
    static constexpr auto options = normalize_options(options_type);
};

template <typename t_type>
struct is_db_column : std::false_type {};
template <fixed_string name, typename t_type, db_column_options options_type>
struct is_db_column<db_column<name, t_type, options_type>> : std::true_type {};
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
struct is_db_member_valid : std::bool_constant<is_db_column<t_type>::value || is_db_relation<t_type>::value> {};
}  // namespace detail

// Owning SQL entity storage: three-state column values plus relation slots
// (to-one target or entity_rows collection, each unset / null / loaded).
// Members are db_column and SQL relation descriptors with unique names;
// db_entity_base mixes it into an entity host.
template <fixed_string table, typename... members_type>
class db_entity_storage final {
    using flat_members_type = typename detail::flatten_db_members<members_type...>::type;
    static_assert(detail::all_tuple_members<flat_members_type, detail::is_db_member_valid>(), "SQL entities require RUVIA_DB_COLUMN or SQL relation descriptors");
    static_assert(((is_db_column<members_type>::value || is_db_relation<members_type>::value || detail::is_db_relation_pack<members_type>::value) && ...), "SQL entities require RUVIA_DB_COLUMN, SQL relation, or RUVIA_DB_RELATIONS descriptors");
    using columns_tuple_type = typename detail::tuple_filter_from_tuple<is_db_column, flat_members_type>::type;
    using relations_tuple_type = typename detail::tuple_filter_from_tuple<is_db_relation, flat_members_type>::type;
    static_assert(detail::unique_entity_tuple_members<flat_members_type>(), "duplicate database entity member name");
    static consteval std::size_t count_lifecycle_columns(auto predicate) noexcept {
        return [&]<typename... cols>(std::tuple<cols...>*) {
            return (std::size_t{predicate(cols::options)} + ... + std::size_t{0});
        }(static_cast<columns_tuple_type*>(nullptr));
    }
    static_assert(count_lifecycle_columns([](const auto& opts) {
        return opts.create_date_;
    }) <= 1,
        "database entity may declare at most one create_date_ column");
    static_assert(count_lifecycle_columns([](const auto& opts) {
        return opts.update_date_;
    }) <= 1,
        "database entity may declare at most one update_date_ column");
    static_assert(count_lifecycle_columns([](const auto& opts) {
        return opts.delete_date_;
    }) <= 1,
        "database entity may declare at most one delete_date_ column");
    static_assert(count_lifecycle_columns([](const auto& opts) {
        return opts.version_;
    }) <= 1,
        "database entity may declare at most one version_ column");
    template <typename r_type>
    using relation_slot_type = detail::db_relation_slot<typename r_type::target_entity_type, r_type::is_collection>;
    template <std::size_t... indexes>
    static auto make_relation_slots(std::index_sequence<indexes...>) {
        return std::tuple<relation_slot_type<std::tuple_element_t<indexes, relations_tuple_type>>...>{};
    }
    using column_storage = typename detail::entity_storage_from_tuple<columns_tuple_type>::type;
    using relation_slots_type = decltype(make_relation_slots(std::make_index_sequence<std::tuple_size_v<relations_tuple_type>>{}));
    template <fixed_string name>
    static consteval std::size_t relation_index() {
        constexpr auto result_value = detail::descriptor_index<relations_tuple_type, name>();
        static_assert(result_value < std::tuple_size_v<relations_tuple_type>, "unknown database entity relation");
        return result_value;
    }
    // Member names are unique across columns and relations.
    template <fixed_string name>
    static consteval bool is_relation() {
        return detail::descriptor_index<relations_tuple_type, name>() < std::tuple_size_v<relations_tuple_type>;
    }
    template <fixed_string name>
    auto& relation_slot() noexcept {
        return std::get<relation_index<name>()>(relation_slots_);
    }
    template <fixed_string name>
    const auto& relation_slot() const noexcept {
        return std::get<relation_index<name>()>(relation_slots_);
    }
    // Only the selected member kind is inspected; column lookup rejects relation names.
    template <fixed_string name>
    static consteval bool nothrow_reset() noexcept {
        if constexpr (is_relation<name>()) {
            return noexcept(std::declval<db_entity_storage&>().template relation_slot<name>().reset());
        } else {
            return noexcept(std::declval<column_storage&>().template reset<name>());
        }
    }
    template <fixed_string name, bool relation = is_relation<name>()>
    struct relation_value_traits {};
    template <fixed_string name>
    struct relation_value_traits<name, true> {
        using descriptor_type = std::tuple_element_t<detail::descriptor_index<relations_tuple_type, name>(), relations_tuple_type>;
        using stored_type = typename relation_slot_type<descriptor_type>::stored_type;
    };
    template <fixed_string name, bool relation = is_relation<name>()>
    struct member_value_traits {
        using type = typename column_storage::template column_value_type<name>;
    };
    template <fixed_string name>
    struct member_value_traits<name, true> {
        using type = typename relation_value_traits<name>::stored_type;
    };

public:
    using columns_type = columns_tuple_type;
    using relations_type = relations_tuple_type;
    template <fixed_string name>
    using member_value_type = typename member_value_traits<name>::type;
    template <fixed_string name>
    using field_value_type = member_value_type<name>;
    template <fixed_string name>
    using relation_value_type = typename relation_value_traits<name>::stored_type;
    static constexpr std::string_view table_name() noexcept {
        return table.view();
    }
    template <fixed_string name>
    static consteval std::size_t column_index() {
        return column_storage::template column_index<name>();
    }
    template <fixed_string name>
    static consteval std::string_view column_name() noexcept {
        return column_storage::template column_name<name>();
    }
    db_entity_storage() = default;
    db_entity_storage(const db_entity_storage&) = delete;
    db_entity_storage& operator=(const db_entity_storage&) = delete;
    db_entity_storage(db_entity_storage&&) noexcept = default;
    db_entity_storage& operator=(db_entity_storage&&) noexcept = default;
    [[nodiscard]] db_entity_storage clone() const {
        db_entity_storage copy;
        copy.columns_ = columns_.clone();
        [&]<std::size_t... i>(std::index_sequence<i...>) {
            ((std::get<i>(copy.relation_slots_) = std::get<i>(relation_slots_).clone()), ...);
        }(std::make_index_sequence<std::tuple_size_v<relations_tuple_type>>{});
        return copy;
    }
    template <fixed_string name>
    [[nodiscard]] const member_value_type<name>& get() const& RUVIA_LIFETIMEBOUND {
        if constexpr (is_relation<name>()) {
            const auto& s = relation_slot<name>();
            if (s.state_ != decltype(s.state_)::value) {
                throw std::logic_error("database entity relation is not loaded");
            }
            return *s.value_;
        } else {
            return columns_.template get<name>();
        }
    }
    template <fixed_string name>
    const member_value_type<name>& get() const&& = delete;
    template <fixed_string name>
    [[nodiscard]] member_value_type<name> take() && {
        if constexpr (is_relation<name>()) {
            auto& s = relation_slot<name>();
            if (s.state_ != decltype(s.state_)::value) {
                throw std::logic_error("database entity relation is not loaded");
            }
            auto taken = std::move(*s.value_);
            s.reset();
            return taken;
        } else {
            return std::move(columns_).template take<name>();
        }
    }
    template <fixed_string name>
        requires(is_relation<name>() && !relation_value_traits<name>::descriptor_type::is_collection)
    [[nodiscard]] relation_value_type<name>& emplace_relation() & RUVIA_LIFETIMEBOUND {
        auto& slot = relation_slot<name>();
        using stored_type = typename std::remove_reference_t<decltype(slot)>::stored_type;
        slot.value_ = std::make_unique<stored_type>();
        slot.state_ = decltype(slot.state_)::value;
        return *slot.value_;
    }
    template <fixed_string name>
        requires(is_relation<name>() && !relation_value_traits<name>::descriptor_type::is_collection)
    relation_value_type<name>& emplace_relation() && = delete;
    template <fixed_string name>
        requires(is_relation<name>() && relation_value_traits<name>::descriptor_type::is_collection)
    [[nodiscard]] relation_value_type<name>& ensure_relation_collection() & RUVIA_LIFETIMEBOUND {
        auto& slot = relation_slot<name>();
        if (slot.state_ != decltype(slot.state_)::value) {
            using stored_type = typename std::remove_reference_t<decltype(slot)>::stored_type;
            slot.value_ = std::make_unique<stored_type>();
            slot.state_ = decltype(slot.state_)::value;
        }
        return *slot.value_;
    }
    template <fixed_string name>
        requires(is_relation<name>() && relation_value_traits<name>::descriptor_type::is_collection)
    relation_value_type<name>& ensure_relation_collection() && = delete;
    // Mutable access to a loaded relation: the to-one target or the
    // entity_rows collection. Throws std::logic_error when not loaded.
    template <fixed_string name>
        requires(is_relation<name>())
    [[nodiscard]] relation_value_type<name>& mutable_relation() & RUVIA_LIFETIMEBOUND {
        auto& slot = relation_slot<name>();
        if (slot.state_ != decltype(slot.state_)::value) {
            throw std::logic_error("database entity relation is not loaded");
        }
        return *slot.value_;
    }
    template <fixed_string name>
        requires(is_relation<name>())
    relation_value_type<name>& mutable_relation() && = delete;
    template <fixed_string name>
    void set_relation_null() noexcept
        requires(is_relation<name>() && !std::tuple_element_t<relation_index<name>(), relations_type>::is_collection)
    {
        auto& slot = relation_slot<name>();
        slot.reset();
        slot.state_ = decltype(slot.state_)::null;
    }
    template <fixed_string name, typename v_type>
    void set(v_type&& value) {
        static_assert(!is_relation<name>(), "relations cannot be assigned; use relation loading access");
        columns_.template set<name>(std::forward<v_type>(value));
    }
    template <fixed_string name>
    void set_null() noexcept(noexcept(columns_.template set_null<name>()))
        requires(!is_relation<name>() && std::tuple_element_t<column_index<name>(), columns_type>::options.nullable_)
    {
        columns_.template set_null<name>();
    }
    template <fixed_string name>
    void reset() noexcept(nothrow_reset<name>()) {
        if constexpr (is_relation<name>()) {
            relation_slot<name>().reset();
        } else {
            columns_.template reset<name>();
        }
    }
    template <fixed_string name>
    [[nodiscard]] bool is_set() const noexcept {
        if constexpr (is_relation<name>()) {
            return relation_slot<name>().state_ != decltype(relation_slot<name>().state_)::unset;
        } else {
            return columns_.template is_set<name>();
        }
    }
    template <fixed_string name>
    [[nodiscard]] bool is_loaded() const noexcept {
        return is_set<name>();
    }
    template <fixed_string name>
    [[nodiscard]] bool is_null() const noexcept {
        if constexpr (is_relation<name>()) {
            return relation_slot<name>().state_ == decltype(relation_slot<name>().state_)::null;
        } else {
            return columns_.template is_null<name>();
        }
    }
    template <fixed_string name>
    [[nodiscard]] bool has_value() const noexcept {
        if constexpr (is_relation<name>()) {
            return relation_slot<name>().state_ == decltype(relation_slot<name>().state_)::value;
        } else {
            return columns_.template has_value<name>();
        }
    }
    [[nodiscard]] bool is_dirty() const noexcept {
        return columns_.is_dirty();
    }
    template <fixed_string name>
    [[nodiscard]] bool is_dirty() const noexcept
        requires(!is_relation<name>())
    {
        return columns_.template is_dirty<name>();
    }
    [[nodiscard]] bool is_column_dirty(std::size_t index) const noexcept {
        return columns_.is_column_dirty(index);
    }
    template <fixed_string name>
    void mark_dirty() noexcept
        requires(!is_relation<name>())
    {
        columns_.template mark_dirty<name>();
    }
    void clear_dirty() noexcept {
        columns_.clear_dirty();
    }
    template <fixed_string name>
    void clear_dirty() noexcept
        requires(!is_relation<name>())
    {
        columns_.template clear_dirty<name>();
    }

private:
    column_storage columns_;
    relation_slots_type relation_slots_;
};

namespace detail {

template <typename columns>
inline constexpr bool sql_columns = []<std::size_t... indices>(std::index_sequence<indices...>) {
    return (is_db_column<std::tuple_element_t<indices, columns>>::value && ...);
}(std::make_index_sequence<std::tuple_size_v<columns>>{});

}  // namespace detail

template <typename entity>
concept db_entity = requires(const entity& value) {
    typename entity::columns_type;
    typename entity::relations_type;
    typename entity::db_entity_type;
    requires std::same_as<entity, typename entity::db_entity_type>;
    requires detail::sql_columns<typename entity::columns_type>;
    { entity::table_name() } -> std::convertible_to<std::string_view>;
};

template <typename projection>
concept db_projection = requires(const projection& value) {
    typename projection::columns_type;
    typename projection::db_projection_type;
    requires std::same_as<projection, typename projection::db_projection_type>;
    requires detail::sql_columns<typename projection::columns_type>;
};

template <typename e_type, fixed_string field_name>
class db_field_reference final {
    static_assert(db_entity<e_type>, "SQL field references require a DB entity");
    static_assert(e_type::template column_index<field_name>() < std::tuple_size_v<typename e_type::columns_type>);
    using column_type = std::tuple_element_t<e_type::template column_index<field_name>(), typename e_type::columns_type>;
    using raw_value_type = typename column_type::value_type;
    static constexpr bool is_writable = detail::is_writable_db_column<column_type>();
    static constexpr bool is_numeric = detail::is_numeric_db_column<column_type>();
    static constexpr bool is_array = detail::is_std_vector<raw_value_type>::value;

public:
    using entity_type = e_type;
    using in_value_type = std::conditional_t<
        std::same_as<raw_value_type, std::string> || std::same_as<raw_value_type, model_string>,
        std::string_view,
        std::conditional_t<std::same_as<raw_value_type, model_bytes>, byte_view, raw_value_type>>;

    constexpr db_field_reference() noexcept = default;
    explicit constexpr db_field_reference(borrowed_text alias) noexcept :
        alias_(alias) {}
    constexpr db_field_reference(const db_field_reference&) noexcept = default;
    constexpr db_field_reference(db_field_reference&&) noexcept = default;
    constexpr db_field_reference& operator=(const db_field_reference&) noexcept = default;
    constexpr db_field_reference& operator=(db_field_reference&&) noexcept = default;

    [[nodiscard]] static constexpr std::string_view name() noexcept {
        return field_name.view();
    }
    [[nodiscard]] static constexpr std::string_view table_name() noexcept {
        return e_type::table_name();
    }
    [[nodiscard]] constexpr std::string_view alias() const noexcept {
        return alias_;
    }
    [[nodiscard]] constexpr db_field_reference with_alias(borrowed_text alias) const noexcept {
        return db_field_reference(alias);
    }
    [[nodiscard]] db_expr to_expr() const {
        return db_expr(detail::db_owned_expression::make_static_column(field_name.view(), e_type::table_name(), alias_));
    }
    [[nodiscard]] operator db_expr() const {
        return to_expr();
    }
    [[nodiscard]] db_expr excluded() const noexcept {
        return db_expr(detail::db_owned_expression::make_static_excluded(field_name.view()));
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
            { s.query() } -> std::same_as<const db_query&>;
        }
    [[nodiscard]] db_predicate in(const subquery_type& subquery) const {
        return compare_subquery(detail::db_binary_op::in, subquery.query());
    }
    template <typename subquery_type>
        requires requires(const subquery_type& s) {
            { s.query() } -> std::same_as<const db_query&>;
        }
    [[nodiscard]] db_predicate not_in(const subquery_type& subquery) const {
        return compare_subquery(detail::db_binary_op::not_in, subquery.query());
    }

    [[nodiscard]] db_selection select() const {
        return as(field_name.view());
    }
    [[nodiscard]] db_selection as(borrowed_text alias_name) const {
        return to_expr().as(alias_name);
    }
    template <db_parameter v_type>
    [[nodiscard]] db_selection coalesce(v_type&& fallback, borrowed_text alias_name = field_name.view()) const {
        return db_expr::coalesce({to_expr(), db_expr::value(std::forward<v_type>(fallback))}).as(alias_name);
    }
    [[nodiscard]] db_selection coalesce_text(std::string_view fallback = {}, borrowed_text alias_name = field_name.view()) const {
        auto col_expr = to_expr();
        if constexpr (column_type::data_type != db_data_type::text && column_type::data_type != db_data_type::varchar && column_type::data_type != db_data_type::char_) {
            col_expr = col_expr.cast(db_data_type::text);
        }
        return db_expr::coalesce({col_expr, db_expr::value(fallback)}).as(alias_name);
    }

    template <db_parameter v_type>
        requires(is_writable && (!std::same_as<std::remove_cvref_t<v_type>, std::nullptr_t> || column_type::options.nullable_))
    [[nodiscard]] db_assignment set(v_type&& value) const {
        return db_assignment{field_name.view(), db_expr::value(std::forward<v_type>(value))};
    }
    [[nodiscard]] db_assignment set(const db_expr& value) const
        requires is_writable
    {
        if (value.empty()) {
            throw std::invalid_argument("cannot assign an empty database expression");
        }
        return db_assignment{field_name.view(), value};
    }
    [[nodiscard]] db_assignment set_null() const
        requires(is_writable && column_type::options.nullable_)
    {
        return db_assignment{field_name.view(), db_expr::null()};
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
        return db_assignment{field_name.view(), std::move(expr)};
    }
    [[nodiscard]] db_assignment set_default() const
        requires is_writable
    {
        return db_assignment{field_name.view(), db_expr::default_value()};
    }
    [[nodiscard]] db_assignment set_now() const
        requires is_writable
    {
        return db_assignment{field_name.view(), db_expr::now()};
    }
    [[nodiscard]] db_assignment set_excluded() const
        requires is_writable
    {
        return db_assignment{field_name.view(), excluded()};
    }
    template <typename number_type = std::int64_t>
        requires(is_writable && is_numeric && (std::integral<number_type> || std::floating_point<number_type>) && !std::same_as<number_type, bool>)
    [[nodiscard]] db_assignment increment(number_type value = number_type{1}) const {
        return db_assignment{field_name.view(), to_expr() + value};
    }
    template <typename number_type = std::int64_t>
        requires(is_writable && is_numeric && (std::integral<number_type> || std::floating_point<number_type>) && !std::same_as<number_type, bool>)
    [[nodiscard]] db_assignment decrement(number_type value = number_type{1}) const {
        return db_assignment{field_name.view(), to_expr() - value};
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

template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator+(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() + std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator+(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) + rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator-(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() - std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator-(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) - rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator*(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() * std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator*(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) * rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator/(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() / std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator/(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) / rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator%(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() % std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator%(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) % rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator&(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() & std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator&(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) & rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator|(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() | std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator|(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) | rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator^(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() ^ std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_expr operator^(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) ^ rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator==(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() == std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator==(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) == rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator!=(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() != std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator!=(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) != rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() < std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) < rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<=(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() <= std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator<=(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) <= rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() > std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) > rhs.to_expr();
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>=(const db_field_reference<e_type, field_name>& lhs, v_type&& rhs) {
    return lhs.to_expr() >= std::forward<v_type>(rhs);
}
template <typename e_type, fixed_string field_name, db_scalar_operand v_type>
[[nodiscard]] db_predicate operator>=(v_type&& lhs, const db_field_reference<e_type, field_name>& rhs) {
    return std::forward<v_type>(lhs) >= rhs.to_expr();
}

#define RUVIA_DB_COLUMN(name, value_type, ...) ::ruvia::db_column<::ruvia::fixed_string{#name}, value_type __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_DB_JOIN_COLUMN(local, referenced) ::ruvia::db_join_column<::ruvia::fixed_string{#local}, ::ruvia::fixed_string{#referenced}>
#define RUVIA_DB_JOIN_COLUMNS(...) ::ruvia::db_join_columns<__VA_ARGS__>
#define RUVIA_DB_INVERSE(name) ::ruvia::db_inverse<::ruvia::fixed_string{#name}>
#define RUVIA_DB_JOIN_TABLE(table, owner_columns_type, inverse_columns_type) ::ruvia::db_join_table<::ruvia::fixed_string{table}, owner_columns_type, inverse_columns_type>
#define RUVIA_DB_MANY_TO_ONE(name, target, ...) ::ruvia::db_many_to_one<::ruvia::fixed_string{#name}, target __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_DB_ONE_TO_ONE(name, target, ...) ::ruvia::db_one_to_one<::ruvia::fixed_string{#name}, target __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_DB_ONE_TO_MANY(name, target, inverse) ::ruvia::db_one_to_many<::ruvia::fixed_string{#name}, target, ::ruvia::fixed_string{#inverse}>
#define RUVIA_DB_MANY_TO_MANY(name, target, mapping_type) ::ruvia::db_many_to_many<::ruvia::fixed_string{#name}, target, mapping_type>
#define RUVIA_DB_RELATIONS(...) ::ruvia::db_relation_pack<__VA_ARGS__>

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
    [[nodiscard]] constexpr operator borrowed_text() const noexcept {
        return borrowed_text(relation_path.view());
    }
};

// Zero-overhead CRTP host of a SQL entity: `struct user final :
// db_entity_base<user, "users", members...> {};` satisfies db_entity.
// set<field>() 检查整数范围与有限浮点溢出，数组及 optional 元素递归使用相同规则。
// 整数列不隐式接受浮点输入；调用方须显式选择转换策略。失败保留原值和 unset/null 状态。
template <typename derived_type, fixed_string table, typename... members_type>
class db_entity_base : public entity_owner<derived_type, db_entity_storage<table, members_type...>> {
    using storage_type = db_entity_storage<table, members_type...>;

public:
    using db_entity_type = derived_type;
    using relations_type = typename storage_type::relations_type;

    template <fixed_string relation_name>
    using relation_value_type = typename storage_type::template relation_value_type<relation_name>;

    static constexpr std::string_view table_name() noexcept {
        return storage_type::table_name();
    }
    template <fixed_string field_name>
    [[nodiscard]] static constexpr db_field_reference<derived_type, field_name> column(borrowed_text alias = {}) noexcept {
        return db_field_reference<derived_type, field_name>(alias);
    }
    template <fixed_string relation_path>
    [[nodiscard]] static consteval db_relation_reference<derived_type, relation_path> relation() noexcept {
        return db_relation_reference<derived_type, relation_path>{};
    }
    template <fixed_string relation_name>
        requires requires(storage_type& owned) { owned.template emplace_relation<relation_name>(); }
    [[nodiscard]] relation_value_type<relation_name>& emplace_relation() & RUVIA_LIFETIMEBOUND {
        return this->storage().template emplace_relation<relation_name>();
    }
    template <fixed_string relation_name>
        requires requires(storage_type& owned) { owned.template emplace_relation<relation_name>(); }
    relation_value_type<relation_name>& emplace_relation() && = delete;
    template <fixed_string relation_name>
        requires requires(storage_type& owned) { owned.template ensure_relation_collection<relation_name>(); }
    [[nodiscard]] relation_value_type<relation_name>& ensure_relation_collection() & RUVIA_LIFETIMEBOUND {
        return this->storage().template ensure_relation_collection<relation_name>();
    }
    template <fixed_string relation_name>
        requires requires(storage_type& owned) { owned.template ensure_relation_collection<relation_name>(); }
    relation_value_type<relation_name>& ensure_relation_collection() && = delete;
    template <fixed_string relation_name>
        requires requires(storage_type& owned) { owned.template mutable_relation<relation_name>(); }
    [[nodiscard]] relation_value_type<relation_name>& mutable_relation() & RUVIA_LIFETIMEBOUND {
        return this->storage().template mutable_relation<relation_name>();
    }
    template <fixed_string relation_name>
        requires requires(storage_type& owned) { owned.template mutable_relation<relation_name>(); }
    relation_value_type<relation_name>& mutable_relation() && = delete;
    template <fixed_string relation_name>
    derived_type& set_relation_null() & noexcept RUVIA_LIFETIMEBOUND
        requires requires(storage_type& owned) { owned.template set_relation_null<relation_name>(); }
    {
        this->storage().template set_relation_null<relation_name>();
        return static_cast<derived_type&>(*this);
    }
    template <fixed_string relation_name>
    derived_type& set_relation_null() && = delete;
};

// Zero-overhead CRTP host of a SQL projection: `struct summary final :
// db_projection_base<summary, columns...> {};` satisfies db_projection.
template <typename derived_type, typename... columns>
class db_projection_base : public entity_owner<derived_type, entity_value_storage<columns...>> {
    static_assert((is_db_column<columns>::value && ...), "SQL projections require RUVIA_DB_COLUMN descriptors");

public:
    using db_projection_type = derived_type;
};

#define RUVIA_DB_ENTITY(name, table, ...) \
    struct name final : ::ruvia::db_entity_base<name, ::ruvia::fixed_string{table} __VA_OPT__(, ) __VA_ARGS__> {}

#define RUVIA_DB_PROJECTION(name, ...) \
    struct name final : ::ruvia::db_projection_base<name __VA_OPT__(, ) __VA_ARGS__> {}

}  // namespace ruvia

namespace ruvia::detail {

template <typename entity_type, fixed_string name>
struct db_relation_named final {
    static constexpr auto index = descriptor_index<typename entity_type::relations_type, name>();
    static_assert(index < std::tuple_size_v<typename entity_type::relations_type>, "unknown inverse database relation");
    using type = std::tuple_element_t<index, typename entity_type::relations_type>;
};

template <typename tuple_type>
struct reverse_db_join_columns;
template <typename... columns_type>
struct reverse_db_join_columns<std::tuple<columns_type...>> final {
    using type = std::tuple<db_join_column<columns_type::referenced, columns_type::local>...>;
};

// An owning one-to-one relation stores its join columns exactly like an owning
// many-to-one relation, so both normalize to the same mapping.
template <typename relation_type>
consteval db_relation_kind db_relation_mapping_kind() noexcept {
    return relation_type::kind == db_relation_kind::one_to_one && relation_type::is_owning ? db_relation_kind::many_to_one : relation_type::kind;
}

// One normalized mapping is consumed by schema generation and query planning.
// Target metadata is deliberately inspected only when a mapping is consumed,
// so mutually recursive and self-referential entity declarations stay valid.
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
            (void)source::template column_index<column_type::referenced>();
        });
        for_each_descriptor<other_type>([]<typename column_type, std::size_t> {
            (void)target_type::template column_index<column_type::referenced>();
        });
    } else {
        using columns_type = typename mapping_type::join_columns_type;
        static_assert(std::tuple_size_v<columns_type> > 0, "a database relation requires join columns");
        static_assert(unique_db_join_columns<columns_type>(), "database relation column mappings must be nonempty and unique");
        for_each_descriptor<columns_type>([]<typename column_type, std::size_t> {
            (void)source::template column_index<column_type::local>();
            (void)target_type::template column_index<column_type::referenced>();
        });
    }
}

template <typename entity_type>
consteval std::size_t db_primary_key_count() {
    std::size_t count = 0;
    for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t> {
        count += column_type::options.primary_key_ ? 1 : 0;
    });
    return count;
}

template <typename entity_type>
consteval auto db_primary_key_columns() {
    std::array<std::string_view, db_primary_key_count<entity_type>()> result_value{};
    std::size_t i = 0;
    for_each_descriptor<typename entity_type::columns_type>([&]<typename column_type, std::size_t> {
        if constexpr (column_type::options.primary_key_) {
            result_value[i++] = column_type::name.view();
        }
    });
    return result_value;
}

}  // namespace ruvia::detail

#endif  // RUVIA_ENABLE_DATABASE
