#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <functional>
#include <initializer_list>
#include <iterator>
#include <limits>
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

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/capability_scope.h"
#include "ruvia/db_config.h"
#include "ruvia/decimal_text.h"
#include "ruvia/entity_storage.h"
#include "ruvia/fixed_string.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_value.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_timer.h"

namespace ruvia {

class application;
class router;
class test_app;
class db_value;
class pg_executor;
class pg_transaction;

namespace detail {

struct mariadb_driver;
struct postgresql_driver;
template <typename driver_type>
class db_pool;

// Closed, allocation-free reference to one concrete database pool. Database
// operations cross exactly one explicit branch; there is no virtual dispatch,
// shared ownership, or request-path allocation.
using db_pool_ref_type = std::variant<std::monostate, db_pool<mariadb_driver>*, db_pool<postgresql_driver>*>;

// Table generations touched by SQL, independent of the statement's result shape.
struct db_write_set final {
    std::vector<std::string> tables_;
    bool wildcard_{false};
    [[nodiscard]] bool empty() const noexcept {
        return tables_.empty() && !wildcard_;
    }
    void collect(std::string_view sql, db_driver dialect = db_driver::unspecified);
    void merge_from(db_write_set&& other);
};

inline void append_db_number(std::string& output, std::int64_t value) {
    append_decimal(output, value);
}

inline void append_db_number(std::string& output, std::uint64_t value) {
    append_decimal(output, value);
}

template <std::floating_point number_type>
inline void append_db_number(std::string& output, number_type value) {
    // SQL numeric literals cannot contain the inf/nan spellings of to_chars.
    append_finite_number(output, value, "database floating-point value must be finite", "database floating-point value cannot be formatted");
}

// The result shapes a repository builder derives from one query. An id-keyed
// cache entry ignores the SQL, so its key holds the caller's cache id and the
// shape as separate parts, and removing that id removes every shape.
enum class db_cache_shape : std::uint8_t {
    rows,
    one,
    exists,
    count,
};

}  // namespace detail

enum class db_error_kind : std::uint8_t {
    unique_violation,
    foreign_key_violation,
    check_violation,
    not_null_violation,
    serialization_failure,
    deadlock_detected,
    lock_timeout,
    statement_timeout,
    connection_lost,
    syntax_or_schema_error,
    data_conversion_error,
    protocol_mismatch,
    other,
};

struct db_error_info final {
    db_error_kind kind_{db_error_kind::other};
    std::optional<std::int64_t> vendor_code_{std::nullopt};
    std::string_view sqlstate_{};
    std::string_view server_message_{};
    std::string_view constraint_name_{};
    std::string_view table_name_{};
    std::string_view column_name_{};
};

class db_error final : public std::system_error {
private:
    struct detail_payload final {
        std::string sqlstate_;
        std::string server_message_;
        std::string constraint_name_;
        std::string table_name_;
        std::string column_name_;
    };

public:
    db_error(backend_error_code code, std::optional<db_driver> driver, std::string_view message) :
        db_error(code, driver, message, default_error_info(code)) {}

    db_error(backend_error_code code, std::optional<db_driver> driver, std::string_view message, db_error_info info) :
        std::system_error(make_error_code(code), std::string(message)),
        kind_(info.kind_),
        driver_(driver),
        vendor_code_(info.vendor_code_),
        details_(
            (!info.sqlstate_.empty() || !info.server_message_.empty() || !info.constraint_name_.empty() || !info.table_name_.empty() || !info.column_name_.empty())
                ? std::make_shared<const detail_payload>(detail_payload{
                      std::string(info.sqlstate_),
                      std::string(info.server_message_),
                      std::string(info.constraint_name_),
                      std::string(info.table_name_),
                      std::string(info.column_name_),
                  })
                : nullptr) {}

    db_error(const db_error&) noexcept = default;
    db_error(db_error&&) noexcept = default;
    db_error& operator=(const db_error&) noexcept = default;
    db_error& operator=(db_error&&) noexcept = default;

    [[nodiscard]] db_error_kind kind() const noexcept {
        return kind_;
    }

    [[nodiscard]] std::optional<db_driver> driver() const noexcept {
        return driver_;
    }

    [[nodiscard]] std::optional<std::int64_t> vendor_code() const noexcept {
        return vendor_code_;
    }

    [[nodiscard]] std::optional<std::string_view> sqlstate() const& noexcept RUVIA_LIFETIMEBOUND {
        return optional_detail(&detail_payload::sqlstate_);
    }

    [[nodiscard]] std::optional<std::string_view> sqlstate() const&& = delete;

    [[nodiscard]] std::optional<std::string_view> server_message() const& noexcept RUVIA_LIFETIMEBOUND {
        return optional_detail(&detail_payload::server_message_);
    }

    [[nodiscard]] std::optional<std::string_view> server_message() const&& = delete;

    [[nodiscard]] std::optional<std::string_view> constraint_name() const& noexcept RUVIA_LIFETIMEBOUND {
        return optional_detail(&detail_payload::constraint_name_);
    }

    [[nodiscard]] std::optional<std::string_view> constraint_name() const&& = delete;

    [[nodiscard]] std::optional<std::string_view> table_name() const& noexcept RUVIA_LIFETIMEBOUND {
        return optional_detail(&detail_payload::table_name_);
    }

    [[nodiscard]] std::optional<std::string_view> table_name() const&& = delete;

    [[nodiscard]] std::optional<std::string_view> column_name() const& noexcept RUVIA_LIFETIMEBOUND {
        return optional_detail(&detail_payload::column_name_);
    }

    [[nodiscard]] std::optional<std::string_view> column_name() const&& = delete;

private:
    [[nodiscard]] static constexpr db_error_info default_error_info(backend_error_code code) noexcept {
        switch (code) {
            case backend_error_code::timeout:
                return {.kind_ = db_error_kind::statement_timeout};
            case backend_error_code::connect_failed:
                return {.kind_ = db_error_kind::connection_lost};
            case backend_error_code::protocol_error:
                return {.kind_ = db_error_kind::protocol_mismatch};
            default:
                return {.kind_ = db_error_kind::other};
        }
    }

    [[nodiscard]] std::optional<std::string_view> optional_detail(std::string detail_payload::* field) const& noexcept {
        if (details_ == nullptr || (details_.get()->*field).empty()) {
            return std::nullopt;
        }
        return details_.get()->*field;
    }

    db_error_kind kind_{db_error_kind::other};
    std::optional<db_driver> driver_;
    std::optional<std::int64_t> vendor_code_;
    std::shared_ptr<const detail_payload> details_;
};

// Server-side serialization failures and deadlocks only; connection errors and client timeouts are not retryable.
[[nodiscard]] bool is_retryable_db_error(const db_error& error) noexcept;

namespace detail {

class db_registry;
class db_migration_runner;
struct db_value_access;
struct db_result_access;

}  // namespace detail

enum class db_value_type : std::uint8_t {
    null,
    string,
    signed_value,
    unsigned_value,
    double_,
    bool_,
    bytes,
    civil_date,
    utc_microseconds,
    uuid,
    decimal,
};

namespace detail {

template <typename t_type, bool allow_array = true>
struct db_mapped_value_traits : std::bool_constant<text_scalar<t_type> && !std::is_same_v<t_type, std::string_view>> {};

template <typename t_type, bool allow_array>
struct db_mapped_value_traits<std::optional<t_type>, allow_array> : db_mapped_value_traits<t_type, allow_array> {};

template <typename t_type, bool allow_array>
struct db_mapped_value_traits<std::vector<t_type>, allow_array> : std::bool_constant<allow_array && db_mapped_value_traits<t_type, false>::value> {};

}  // namespace detail

// Mapped SQL values own their text/bytes independently of db_rows: numbers, bool,
// std::string, ruvia::model_string, ruvia::model_bytes, uuid, decimal, dates/timestamps,
// RUVIA_ENUM, and one-dimensional std::vector values.
// Optional wrappers preserve ownership, including nullable array elements;
// borrowed views, references, and nested arrays are not mapped value types.
template <typename t_type>
concept db_mapped_value = detail::db_mapped_value_traits<t_type>::value;

class db_value final {
private:
    using storage_type = std::variant<
        std::monostate,
        borrowed_text,
        std::string,
        std::int64_t,
        std::uint64_t,
        double,
        bool,
        borrowed_bytes,
        ruvia::model_bytes,
        ::ruvia::civil_date,
        ::ruvia::utc_microseconds,
        ::ruvia::uuid,
        ::ruvia::decimal>;

public:
    db_value(std::nullptr_t) noexcept;
    // Text and bytes are borrowed until a database operation synchronously clones
    // the parameter. The source must outlive this value; owning container rvalues
    // are rejected so a stored db_value cannot retain a destroyed temporary.
    db_value(const char* value) noexcept;
    db_value(std::string_view value) noexcept;

    template <typename traits_type, typename allocator_type>
    db_value(std::basic_string<char, traits_type, allocator_type>&&) = delete;

    template <typename traits_type, typename allocator_type>
    db_value(const std::basic_string<char, traits_type, allocator_type>&&) = delete;

    db_value(byte_view value) noexcept;
    db_value(const ruvia::model_bytes& value) noexcept;
    db_value(ruvia::model_bytes&&) = delete;
    db_value(const ruvia::model_bytes&&) = delete;

    template <typename allocator_type>
    db_value(const std::vector<std::byte, allocator_type>& value) noexcept :
        db_value(byte_view(value)) {}
    template <typename allocator_type>
    db_value(std::vector<std::byte, allocator_type>&&) = delete;
    template <typename allocator_type>
    db_value(const std::vector<std::byte, allocator_type>&&) = delete;

    db_value(bool value) noexcept;
    db_value(const ::ruvia::uuid& value) noexcept;
    db_value(const ::ruvia::decimal& value) noexcept;
    db_value(::ruvia::civil_date value) noexcept;
    db_value(::ruvia::utc_seconds value);
    db_value(::ruvia::utc_milliseconds value);
    db_value(::ruvia::utc_microseconds value) noexcept;

    template <typename enum_type>
        requires(!std::same_as<std::remove_cvref_t<enum_type>, db_statement_policy> && enum_model<std::remove_cvref_t<enum_type>>)
    db_value(enum_type value) :
        db_value(detail::require_enum_name(value)) {}

    db_value(const db_value& other);
    db_value(db_value&&) noexcept = default;
    db_value& operator=(const db_value&) = delete;
    db_value& operator=(db_value&&) = delete;

    template <typename t_type>
        requires standard_integer<t_type>
    db_value(t_type value) noexcept :
        storage_(make_integer_storage(value)) {}

    // 有限输入超出 double 范围时在构造阶段抛出 std::out_of_range，
    // 不先窄化成无穷大。普通精度舍入及显式非有限输入的后续校验保持不变。
    template <typename t_type>
        requires std::is_floating_point_v<std::remove_cvref_t<t_type>>
    db_value(t_type value) :
        storage_(std::in_place_type<double>, detail::checked_model_float<double>(value)) {}

    // Explicit owning factories for retaining parameter vectors beyond temporary
    // text/byte buffers while keeping borrowing constructors O(1) zero-copy.
    [[nodiscard]] static db_value owned(std::string value) noexcept {
        return db_value(std::in_place_type<std::string>, std::move(value));
    }
    [[nodiscard]] static db_value owned(model_string value) noexcept {
        return db_value(std::in_place_type<std::string>, std::move(value).take_string());
    }
    [[nodiscard]] static db_value owned(std::string_view value) {
        return db_value(std::in_place_type<std::string>, std::string(value));
    }
    [[nodiscard]] static db_value owned(const char* value) {
        return value == nullptr ? db_value(nullptr) : db_value(std::in_place_type<std::string>, std::string(value));
    }
    [[nodiscard]] static db_value owned(ruvia::model_bytes value) noexcept {
        return db_value(std::in_place_type<ruvia::model_bytes>, std::move(value));
    }
    template <typename allocator_type>
    [[nodiscard]] static db_value owned(std::vector<std::byte, allocator_type> value) {
        if constexpr (std::same_as<allocator_type, std::allocator<std::byte>>) {
            return db_value(std::in_place_type<ruvia::model_bytes>, ruvia::model_bytes(std::move(value)));
        } else {
            return db_value(std::in_place_type<ruvia::model_bytes>, ruvia::model_bytes(byte_view(value)));
        }
    }
    [[nodiscard]] static db_value owned(byte_view value) {
        return db_value(std::in_place_type<ruvia::model_bytes>, ruvia::model_bytes(value));
    }
    [[nodiscard]] static inline db_value owned(db_value value);

    // Reading a different alternative throws std::bad_variant_access; values
    // are never coerced. Text and bytes borrow this value and, for borrowed inputs,
    // the original source. Compiled statements own their parameter text and bytes.
    [[nodiscard]] db_value_type type() const noexcept;
    [[nodiscard]] bool is_null() const noexcept {
        return std::holds_alternative<std::monostate>(storage_);
    }
    [[nodiscard]] std::string_view text() const& RUVIA_LIFETIMEBOUND;
    std::string_view text() const&& = delete;
    [[nodiscard]] inline std::string take_text() &&;
    std::string take_text() & = delete;
    [[nodiscard]] byte_view bytes() const& RUVIA_LIFETIMEBOUND;
    byte_view bytes() const&& = delete;
    [[nodiscard]] inline ruvia::model_bytes take_bytes() &&;
    ruvia::model_bytes take_bytes() & = delete;
    [[nodiscard]] std::int64_t signed_value() const;
    [[nodiscard]] std::uint64_t unsigned_value() const;
    [[nodiscard]] double double_value() const;
    [[nodiscard]] bool bool_value() const;
    [[nodiscard]] ::ruvia::civil_date civil_date_value() const;
    [[nodiscard]] ::ruvia::utc_microseconds utc_microseconds_value() const;
    [[nodiscard]] ::ruvia::uuid uuid_value() const;
    [[nodiscard]] ::ruvia::decimal decimal_value() const;

private:
    friend struct detail::db_value_access;

    // Tagged so they never compete with the public borrowing constructors: an
    // owning lvalue argument still borrows through string_view / byte_view.
    db_value(std::in_place_type_t<std::string>, std::string value) noexcept;
    db_value(std::in_place_type_t<ruvia::model_bytes>, ruvia::model_bytes value) noexcept;

    template <typename t_type>
    [[nodiscard]] static storage_type make_integer_storage(t_type value) noexcept {
        if constexpr (std::is_signed_v<std::remove_cvref_t<t_type>>) {
            return storage_type(std::in_place_type<std::int64_t>, static_cast<std::int64_t>(value));
        } else {
            return storage_type(std::in_place_type<std::uint64_t>, static_cast<std::uint64_t>(value));
        }
    }

    [[no_unique_address]] storage_type storage_;
    // 查询编译器可将整数和布尔值的 PostgreSQL 参数类型交给 SQL 上下文决定。
    bool pg_contextual_{false};
};

namespace detail {

struct db_value_access final {
    [[nodiscard]] static bool pg_contextual(const db_value& value) noexcept {
        return value.pg_contextual_;
    }

    static void set_pg_contextual(db_value& value, bool contextual) noexcept {
        value.pg_contextual_ = contextual;
    }

    [[nodiscard]] static db_value owned_string(std::string value) {
        return db_value(std::in_place_type<std::string>, std::move(value));
    }

    [[nodiscard]] static db_value owned_bytes(ruvia::model_bytes value) {
        return db_value(std::in_place_type<ruvia::model_bytes>, std::move(value));
    }

    [[nodiscard]] static db_value own(db_value&& value) {
        if (const auto* borrowed = std::get_if<borrowed_text>(&value.storage_)) {
            return owned_string(std::string(borrowed->view()));
        }
        if (const auto* borrowed = std::get_if<borrowed_bytes>(&value.storage_)) {
            return owned_bytes(ruvia::model_bytes(borrowed->view()));
        }
        return std::move(value);
    }

    [[nodiscard]] static std::string take_text(db_value&& value) {
        if (auto* owned = std::get_if<std::string>(&value.storage_)) {
            auto result_value = std::move(*owned);
            value.storage_.template emplace<std::monostate>();
            return result_value;
        }
        return std::string(std::get<borrowed_text>(value.storage_).view());
    }

    [[nodiscard]] static ruvia::model_bytes take_bytes(db_value&& value) {
        if (auto* owned = std::get_if<ruvia::model_bytes>(&value.storage_)) {
            auto result_value = std::move(*owned);
            value.storage_.template emplace<std::monostate>();
            return result_value;
        }
        return ruvia::model_bytes(std::get<borrowed_bytes>(value.storage_).view());
    }

    // Prepared statement parameters own their text and bytes. Requiring those
    // alternatives gives native protocols a checked borrowing boundary.
    [[nodiscard]] static const std::string& owned_text(const db_value& value) {
        return std::get<std::string>(value.storage_);
    }
    static const std::string& owned_text(const db_value&&) = delete;

    [[nodiscard]] static byte_view owned_byte_span(const db_value& value) {
        return std::get<ruvia::model_bytes>(value.storage_).view();
    }
    static byte_view owned_byte_span(const db_value&&) = delete;
};

template <typename t_type>
inline constexpr bool db_owning_char_string = false;

template <typename traits_type, typename allocator_type>
inline constexpr bool db_owning_char_string<std::basic_string<char, traits_type, allocator_type>> = true;

template <>
inline constexpr bool db_owning_char_string<model_string> = true;

template <typename t_type>
inline constexpr bool db_owning_byte_buffer = false;

template <>
inline constexpr bool db_owning_byte_buffer<ruvia::model_bytes> = true;

template <typename allocator_type>
inline constexpr bool db_owning_byte_buffer<std::vector<std::byte, allocator_type>> = true;

}  // namespace detail

// One value the variadic query()/execute() overloads accept. A type that
// already denotes a whole parameter sequence -- std::span, std::array, or a
// vector of db_value -- cannot construct a db_value, and db_statement_policy is
// excluded so explicit policy arguments never compete with SQL parameters.
template <typename param_type>
concept db_parameter = !std::same_as<std::remove_cvref_t<param_type>, db_statement_policy> &&
    (std::constructible_from<db_value, param_type&&> || detail::db_owning_char_string<std::remove_cvref_t<param_type>> || detail::db_owning_byte_buffer<std::remove_cvref_t<param_type>>);

template <typename... params_type>
concept db_parameter_pack = sizeof...(params_type) > 0 && (db_parameter<params_type> && ...);

namespace detail {

// DB entry points clone each value into their own storage before returning,
// moving rvalue owning string/byte parameters directly into owned storage.
template <typename param_type>
    requires ::ruvia::db_parameter<param_type>
[[nodiscard]] db_value make_immediate_db_parameter(param_type&& param) {
    if constexpr (std::same_as<param_type&&, std::string&&>) {
        return db_value_access::owned_string(std::move(param));
    } else if constexpr (std::same_as<param_type&&, model_string&&>) {
        return db_value_access::owned_string(std::move(param).take_string());
    } else if constexpr (std::same_as<param_type&&, ruvia::model_bytes&&>) {
        return db_value_access::owned_bytes(std::move(param));
    } else if constexpr (std::same_as<param_type&&, std::vector<std::byte>&&>) {
        return db_value_access::owned_bytes(ruvia::model_bytes(std::move(param)));
    } else if constexpr (std::same_as<param_type&&, db_value&&>) {
        return db_value_access::own(std::move(param));
    } else if constexpr (std::same_as<std::remove_cvref_t<param_type>, db_value>) {
        if (param.type() == db_value_type::string) {
            return db_value(param.text());
        }
        if (param.type() == db_value_type::bytes) {
            return db_value(param.bytes());
        }
        return db_value(std::forward<param_type>(param));
    } else if constexpr (db_owning_char_string<std::remove_cvref_t<param_type>>) {
        return db_value(std::string_view(param));
    } else if constexpr (db_owning_byte_buffer<std::remove_cvref_t<param_type>>) {
        return db_value(byte_view(param));
    } else {
        return db_value(std::forward<param_type>(param));
    }
}

}  // namespace detail

inline db_value db_value::owned(db_value value) {
    return detail::db_value_access::own(std::move(value));
}

inline std::string db_value::take_text() && {
    return detail::db_value_access::take_text(std::move(*this));
}

inline ruvia::model_bytes db_value::take_bytes() && {
    return detail::db_value_access::take_bytes(std::move(*this));
}

namespace detail {

enum class db_cell_kind : std::uint8_t {
    null_value,
    wire_text,
    wire_bytes,
    boolean,
    signed_int,
    unsigned_int,
    float32,
    float64,
    date,
    timestamp,
    uuid,
    decimal,
};

struct db_cell_slot final {
    std::uint64_t primary_{0};
    std::uint32_t secondary_{0};
    db_cell_kind kind_{db_cell_kind::null_value};
};
static_assert(sizeof(db_cell_slot) == 16);

struct db_rows_storage final {
    std::vector<std::string> column_names_{};
    std::vector<std::uint32_t> sorted_columns_{};
    std::vector<db_cell_slot> cells_{};
    std::string text_arena_{};
    std::vector<std::byte> byte_arena_{};
    std::vector<::ruvia::decimal> decimals_{};
    std::size_t row_count_{0};
};

struct db_field_decoder;

}  // namespace detail

class db_field final {
public:
    db_field() noexcept = default;
    db_field(const db_field&) noexcept = default;
    db_field& operator=(const db_field&) noexcept = default;
    db_field(db_field&&) noexcept = default;
    db_field& operator=(db_field&&) noexcept = default;

    [[nodiscard]] bool is_null() const noexcept;
    [[nodiscard]] db_value_type type() const noexcept;
    [[nodiscard]] std::optional<std::string_view> raw_text() const noexcept;
    [[nodiscard]] std::optional<byte_view> raw_bytes() const noexcept;

    template <typename t_type>
    [[nodiscard]] tl::expected<std::optional<t_type>, conversion_error> try_as() const;

    template <typename t_type>
    [[nodiscard]] std::optional<t_type> as() const {
        auto result = try_as<t_type>();
        if (!result) {
            throw result.error();
        }
        return std::move(*result);
    }

private:
    friend struct detail::db_result_access;
    friend struct detail::db_field_decoder;
    friend class db_row;
    friend class db_rows;

    db_field(const detail::db_rows_storage* storage, std::uint32_t row_index, std::uint32_t column_index) noexcept :
        storage_(storage),
        row_index_(row_index),
        column_index_(column_index) {}

    [[nodiscard]] const detail::db_cell_slot* slot_ptr() const noexcept;

    const detail::db_rows_storage* storage_{nullptr};
    std::uint32_t row_index_{0};
    std::uint32_t column_index_{0};
};
static_assert(sizeof(db_field) <= 16);

namespace detail {

struct db_field_decoder final {
    [[nodiscard]] static tl::expected<std::optional<bool>, conversion_error> to_bool(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<std::int64_t>, conversion_error> to_signed(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<std::uint64_t>, conversion_error> to_unsigned(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<float>, conversion_error> to_float(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<double>, conversion_error> to_double(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<std::string>, conversion_error> to_string(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<std::string_view>, conversion_error> to_string_view(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<ruvia::model_bytes>, conversion_error> to_bytes(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<byte_view>, conversion_error> to_byte_view(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<civil_date>, conversion_error> to_civil_date(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<utc_microseconds>, conversion_error> to_utc_microseconds(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<uuid>, conversion_error> to_uuid(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<decimal>, conversion_error> to_decimal(const db_field& field);
    [[nodiscard]] static tl::expected<std::optional<db_value>, conversion_error> to_db_value(const db_field& field);

    template <typename t_type>
    [[nodiscard]] static tl::expected<std::optional<t_type>, conversion_error> from_text(std::string_view text) {
        using result_type = tl::expected<std::optional<t_type>, conversion_error>;
        auto parsed = parse_text_scalar<t_type>(text);
        if (parsed) {
            return result_type(tl::in_place, std::in_place, std::move(*parsed));
        }
        const auto code = parsed.error() == text_scalar_parse_error::out_of_range
            ? conversion_error::code_type::out_of_range
            : conversion_error::code_type::invalid_format;
        return tl::unexpected(conversion_error(code, "database field cannot be converted from text"));
    }
};

}  // namespace detail

template <typename t_type>
inline tl::expected<std::optional<t_type>, conversion_error> db_field::try_as() const {
    using value_type = std::remove_cv_t<t_type>;
    using result_type = tl::expected<std::optional<t_type>, conversion_error>;
    if (is_null()) {
        return result_type(tl::in_place, std::nullopt);
    }
    if constexpr (std::same_as<value_type, bool>) {
        return detail::db_field_decoder::to_bool(*this);
    } else if constexpr (detail::is_model_integer<value_type>) {
        if constexpr (std::is_signed_v<value_type>) {
            auto parsed = detail::db_field_decoder::to_signed(*this);
            if (!parsed) {
                return tl::unexpected(parsed.error());
            }
            if (!*parsed) {
                return result_type(tl::in_place, std::nullopt);
            }
            if (!std::in_range<value_type>(**parsed)) {
                return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "database integer out of range"));
            }
            return result_type(tl::in_place, std::in_place, static_cast<value_type>(**parsed));
        } else {
            auto parsed = detail::db_field_decoder::to_unsigned(*this);
            if (!parsed) {
                return tl::unexpected(parsed.error());
            }
            if (!*parsed) {
                return result_type(tl::in_place, std::nullopt);
            }
            if (!std::in_range<value_type>(**parsed)) {
                return tl::unexpected(conversion_error(conversion_error::code_type::out_of_range, "database integer out of range"));
            }
            return result_type(tl::in_place, std::in_place, static_cast<value_type>(**parsed));
        }
    } else if constexpr (std::same_as<value_type, float>) {
        return detail::db_field_decoder::to_float(*this);
    } else if constexpr (std::same_as<value_type, double>) {
        return detail::db_field_decoder::to_double(*this);
    } else if constexpr (std::same_as<value_type, std::string>) {
        return detail::db_field_decoder::to_string(*this);
    } else if constexpr (std::same_as<value_type, model_string>) {
        auto parsed = detail::db_field_decoder::to_string(*this);
        if (!parsed) {
            return tl::unexpected(parsed.error());
        }
        if (!*parsed) {
            return result_type(tl::in_place, std::nullopt);
        }
        return result_type(tl::in_place, std::in_place, model_string(std::move(**parsed)));
    } else if constexpr (std::same_as<value_type, std::string_view>) {
        return detail::db_field_decoder::to_string_view(*this);
    } else if constexpr (std::same_as<value_type, ruvia::model_bytes>) {
        return detail::db_field_decoder::to_bytes(*this);
    } else if constexpr (std::same_as<value_type, byte_view>) {
        return detail::db_field_decoder::to_byte_view(*this);
    } else if constexpr (std::same_as<value_type, civil_date>) {
        return detail::db_field_decoder::to_civil_date(*this);
    } else if constexpr (detail::is_chrono_timestamp<value_type>) {
        auto parsed = detail::db_field_decoder::to_utc_microseconds(*this);
        if (!parsed) {
            return tl::unexpected(parsed.error());
        }
        if (!*parsed) {
            return result_type(tl::in_place, std::nullopt);
        }
        return result_type(tl::in_place, std::in_place, std::chrono::floor<typename value_type::duration>(**parsed));
    } else if constexpr (std::same_as<value_type, uuid>) {
        return detail::db_field_decoder::to_uuid(*this);
    } else if constexpr (std::same_as<value_type, decimal>) {
        return detail::db_field_decoder::to_decimal(*this);
    } else if constexpr (detail::is_ruvia_enum<value_type>) {
        auto text = detail::db_field_decoder::to_string_view(*this);
        if (!text) {
            return tl::unexpected(text.error());
        }
        if (!*text) {
            return result_type(tl::in_place, std::nullopt);
        }
        if (const auto parsed = try_parse_enum<value_type>(**text)) {
            return result_type(tl::in_place, std::in_place, *parsed);
        }
        return tl::unexpected(conversion_error(conversion_error::code_type::invalid_format, "text is not a valid enum value"));
    } else if constexpr (std::same_as<value_type, db_value>) {
        return detail::db_field_decoder::to_db_value(*this);
    } else {
        static_assert(sizeof(value_type) == 0, "unsupported db_field target type");
    }
}

using db_field_lookup = unique_lookup<db_field>;

class db_row final {
public:
    class const_iterator final {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using difference_type = std::ptrdiff_t;
        using value_type = db_field;

        const_iterator() noexcept = default;

        [[nodiscard]] db_field operator*() const noexcept {
            return db_field(storage_, row_index_, column_index_);
        }
        [[nodiscard]] db_field operator[](difference_type offset) const noexcept {
            return db_field(storage_, row_index_, static_cast<std::uint32_t>(static_cast<std::ptrdiff_t>(column_index_) + offset));
        }

        const_iterator& operator++() noexcept {
            ++column_index_;
            return *this;
        }
        const_iterator operator++(int) noexcept {
            auto copy = *this;
            ++column_index_;
            return copy;
        }
        const_iterator& operator--() noexcept {
            --column_index_;
            return *this;
        }
        const_iterator operator--(int) noexcept {
            auto copy = *this;
            --column_index_;
            return copy;
        }
        const_iterator& operator+=(difference_type n) noexcept {
            column_index_ = static_cast<std::uint32_t>(static_cast<difference_type>(column_index_) + n);
            return *this;
        }
        const_iterator& operator-=(difference_type n) noexcept {
            column_index_ = static_cast<std::uint32_t>(static_cast<difference_type>(column_index_) - n);
            return *this;
        }
        [[nodiscard]] friend const_iterator operator+(const_iterator it, difference_type n) noexcept {
            it += n;
            return it;
        }
        [[nodiscard]] friend const_iterator operator+(difference_type n, const_iterator it) noexcept {
            it += n;
            return it;
        }
        [[nodiscard]] friend const_iterator operator-(const_iterator it, difference_type n) noexcept {
            it -= n;
            return it;
        }
        [[nodiscard]] friend difference_type operator-(const const_iterator& left, const const_iterator& right) noexcept {
            return static_cast<difference_type>(left.column_index_) - static_cast<difference_type>(right.column_index_);
        }
        [[nodiscard]] friend auto operator<=>(const const_iterator& left, const const_iterator& right) noexcept {
            return left.column_index_ <=> right.column_index_;
        }
        [[nodiscard]] friend bool operator==(const const_iterator&, const const_iterator&) noexcept = default;

    private:
        friend class db_row;
        const_iterator(const detail::db_rows_storage* storage, std::uint32_t row_index, std::uint32_t column_index) noexcept :
            storage_(storage),
            row_index_(row_index),
            column_index_(column_index) {}

        const detail::db_rows_storage* storage_{nullptr};
        std::uint32_t row_index_{0};
        std::uint32_t column_index_{0};
    };

    db_row() noexcept = default;
    db_row(const db_row&) noexcept = default;
    db_row& operator=(const db_row&) noexcept = default;
    db_row(db_row&&) noexcept = default;
    db_row& operator=(db_row&&) noexcept = default;

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] db_field operator[](std::size_t index) const;
    [[nodiscard]] db_field at(std::size_t index) const {
        return (*this)[index];
    }
    [[nodiscard]] db_field at(std::string_view column) const;
    [[nodiscard]] db_field_lookup find(std::string_view column) const noexcept;
    [[nodiscard]] std::span<const std::string> column_names() const noexcept;
    [[nodiscard]] const_iterator begin() const noexcept {
        return const_iterator(storage_, row_index_, 0);
    }
    [[nodiscard]] const_iterator end() const noexcept {
        return const_iterator(storage_, row_index_, static_cast<std::uint32_t>(size()));
    }

private:
    friend struct detail::db_result_access;
    friend class db_rows;
    friend class db_stream_result;

    db_row(const detail::db_rows_storage* storage, std::uint32_t row_index) noexcept :
        storage_(storage),
        row_index_(row_index) {}

    const detail::db_rows_storage* storage_{nullptr};
    std::uint32_t row_index_{0};
};
static_assert(sizeof(db_row) <= 16);

class request_io_metrics;

namespace detail {

// A database stream or transaction owns one pool lease. Cold guards only
// register lifetime obligations that forbid destroying their owner; they do
// not reserve the operation right. Operating is the sole state that grants
// that right. Closed and Failed are terminal states so a failed lease can
// never be reused accidentally.
template <typename payload>
class db_operation_guard;

template <typename payload>
class db_operation_state final {
public:
    struct closed_type final {};
    struct failed_type final {};

    struct active_type final {
        payload payload_;
    };

    struct operating_type final {
        payload payload_;
    };

    db_operation_state() noexcept = default;

    explicit db_operation_state(payload payload_value) noexcept :
        state_(std::in_place_type<active_type>, std::move(payload_value)) {
        static_assert(std::is_nothrow_move_constructible_v<payload>);
    }

    db_operation_state(const db_operation_state&) = delete;
    db_operation_state& operator=(const db_operation_state&) = delete;
    ~db_operation_state() {
        reset();
    }

    db_operation_state(db_operation_state&&) = delete;
    db_operation_state& operator=(db_operation_state&&) = delete;

    [[nodiscard]] bool active() const noexcept {
        return std::holds_alternative<active_type>(state_);
    }

    [[nodiscard]] bool finished() const noexcept {
        return std::holds_alternative<closed_type>(state_) || std::holds_alternative<failed_type>(state_);
    }
    // Preparation only borrows immutable connection and resource metadata. It
    // never grants the operation right, even while another task holds it.
    [[nodiscard]] const payload& preparation_payload() const {
        if (const auto* active = std::get_if<active_type>(&state_); active != nullptr) {
            return active->payload_;
        }
        if (const auto* operating = std::get_if<operating_type>(&state_); operating != nullptr) {
            return operating->payload_;
        }
        throw std::logic_error("database resource is not active");
    }

    void reset() noexcept {
        if (cold_borrows_ != 0 || std::holds_alternative<operating_type>(state_)) {
            // Destroying the database owner while any operation borrows it would
            // leave that coroutine with a dangling owner, even before start().
            std::terminate();
        }
        if (auto* active = std::get_if<active_type>(&state_); active != nullptr) {
            active->payload_.abort();
        }
        state_.template emplace<closed_type>();
    }

    [[nodiscard]] std::optional<payload> release_active() noexcept {
        if (cold_borrows_ != 0 || std::holds_alternative<operating_type>(state_)) {
            std::terminate();
        }
        if (auto* active = std::get_if<active_type>(&state_); active != nullptr) {
            std::optional<payload> extracted(std::move(active->payload_));
            state_.template emplace<closed_type>();
            return extracted;
        }
        state_.template emplace<closed_type>();
        return std::nullopt;
    }

private:
    friend class db_operation_guard<payload>;

    void register_cold_borrow() noexcept {
        ++cold_borrows_;
    }

    void start() {
        auto* active = std::get_if<active_type>(&state_);
        if (active == nullptr) {
            throw std::logic_error(std::holds_alternative<operating_type>(state_) ? "database operation is already in progress" : "database resource is not active");
        }
        if (cold_borrows_ == 0) {
            std::terminate();
        }
        --cold_borrows_;
        payload payload_value(std::move(active->payload_));
        state_.template emplace<operating_type>(std::move(payload_value));
    }

    void release_cold_borrow() noexcept {
        if (cold_borrows_ == 0) {
            std::terminate();
        }
        --cold_borrows_;
    }

    [[nodiscard]] payload& operation_payload() noexcept {
        auto* operating = std::get_if<operating_type>(&state_);
        if (operating == nullptr) {
            std::terminate();
        }
        return operating->payload_;
    }

    void finish_active() noexcept {
        if (!std::holds_alternative<operating_type>(state_)) {
            std::terminate();
        }
        auto& operating = std::get<operating_type>(state_);
        payload payload_value(std::move(operating.payload_));
        state_.template emplace<active_type>(std::move(payload_value));
    }

    void finish_closed() noexcept {
        if (!std::holds_alternative<operating_type>(state_)) {
            std::terminate();
        }
        state_.template emplace<closed_type>();
    }

    void finish_failed() noexcept {
        if (!std::holds_alternative<operating_type>(state_)) {
            std::terminate();
        }
        state_.template emplace<failed_type>();
    }

    std::variant<closed_type, active_type, operating_type, failed_type> state_{};
    std::size_t cold_borrows_{0};
};

// One operation on a db_operation_state. Construction only registers a cold
// lifetime borrow. start() acquires the exclusive lease when the coroutine
// actually begins. Dropping a cold guard unregisters only its own borrow;
// destroying a started guard without naming an ending fails the lease.
template <typename payload>
class db_operation_guard final {
public:
    using state_type = db_operation_state<payload>;

    explicit db_operation_guard(state_type& state_value) noexcept :
        state_(&state_value) {
        state_->register_cold_borrow();
    }

    db_operation_guard(const db_operation_guard&) = delete;
    db_operation_guard& operator=(const db_operation_guard&) = delete;
    db_operation_guard(db_operation_guard&& other) noexcept :
        state_(std::exchange(other.state_, nullptr)),
        started_(std::exchange(other.started_, false)) {}
    db_operation_guard& operator=(db_operation_guard&&) = delete;

    ~db_operation_guard() {
        if (state_ != nullptr) {
            if (started_) {
                state_->finish_failed();
            } else {
                state_->release_cold_borrow();
            }
        }
    }

    void start() {
        state_->start();
        started_ = true;
    }

    [[nodiscard]] bool finished() const noexcept {
        return state_ != nullptr && state_->finished();
    }
    [[nodiscard]] payload& lease() noexcept {
        if (state_ == nullptr || !started_) {
            std::terminate();
        }
        return state_->operation_payload();
    }

    void finish_active() noexcept {
        state_->finish_active();
        state_ = nullptr;
    }

    void finish_closed() noexcept {
        state_->finish_closed();
        state_ = nullptr;
    }

    void finish_failed() noexcept {
        state_->finish_failed();
        state_ = nullptr;
    }

private:
    state_type* state_;
    bool started_{false};
};

}  // namespace detail

// Result of a statement whose contract is side effects rather than a row set.
// PostgreSQL does not expose a portable connection-level insert id, so that
// value is present only when the selected backend supplied one.
class db_exec_result final {
public:
    [[nodiscard]] constexpr std::uint64_t affected_rows() const noexcept {
        return affected_rows_;
    }

    [[nodiscard]] constexpr std::optional<std::uint64_t> last_insert_id() const noexcept {
        return last_insert_id_;
    }

private:
    friend struct detail::db_result_access;

    constexpr db_exec_result(std::uint64_t affected_rows, std::optional<std::uint64_t> last_insert_id) noexcept :
        affected_rows_(affected_rows),
        last_insert_id_(last_insert_id) {}

    std::uint64_t affected_rows_{0};
    std::optional<std::uint64_t> last_insert_id_;
};

class db_rows final {
public:
    class const_iterator final {
    public:
        using iterator_category = std::random_access_iterator_tag;
        using difference_type = std::ptrdiff_t;
        using value_type = db_row;

        const_iterator() noexcept = default;

        [[nodiscard]] db_row operator*() const noexcept {
            return db_row(storage_, row_index_);
        }
        [[nodiscard]] db_row operator[](difference_type offset) const noexcept {
            return db_row(storage_, static_cast<std::uint32_t>(static_cast<difference_type>(row_index_) + offset));
        }

        const_iterator& operator++() noexcept {
            ++row_index_;
            return *this;
        }
        const_iterator operator++(int) noexcept {
            auto copy = *this;
            ++row_index_;
            return copy;
        }
        const_iterator& operator--() noexcept {
            --row_index_;
            return *this;
        }
        const_iterator operator--(int) noexcept {
            auto copy = *this;
            --row_index_;
            return copy;
        }
        const_iterator& operator+=(difference_type n) noexcept {
            row_index_ = static_cast<std::uint32_t>(static_cast<difference_type>(row_index_) + n);
            return *this;
        }
        const_iterator& operator-=(difference_type n) noexcept {
            row_index_ = static_cast<std::uint32_t>(static_cast<difference_type>(row_index_) - n);
            return *this;
        }
        [[nodiscard]] friend const_iterator operator+(const_iterator it, difference_type n) noexcept {
            it += n;
            return it;
        }
        [[nodiscard]] friend const_iterator operator+(difference_type n, const_iterator it) noexcept {
            it += n;
            return it;
        }
        [[nodiscard]] friend const_iterator operator-(const_iterator it, difference_type n) noexcept {
            it -= n;
            return it;
        }
        [[nodiscard]] friend difference_type operator-(const const_iterator& left, const const_iterator& right) noexcept {
            return static_cast<difference_type>(left.row_index_) - static_cast<difference_type>(right.row_index_);
        }
        [[nodiscard]] friend auto operator<=>(const const_iterator& left, const const_iterator& right) noexcept {
            return left.row_index_ <=> right.row_index_;
        }
        [[nodiscard]] friend bool operator==(const const_iterator&, const const_iterator&) noexcept = default;

    private:
        friend class db_rows;
        const_iterator(const detail::db_rows_storage* storage, std::uint32_t row_index) noexcept :
            storage_(storage),
            row_index_(row_index) {}

        const detail::db_rows_storage* storage_{nullptr};
        std::uint32_t row_index_{0};
    };

    db_rows(const db_rows&) = delete;
    db_rows& operator=(const db_rows&) = delete;
    db_rows(db_rows&& other) noexcept;
    db_rows& operator=(db_rows&& other) noexcept;
    ~db_rows();

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] db_row operator[](std::size_t index) const& RUVIA_LIFETIMEBOUND;
    db_row operator[](std::size_t index) const&& = delete;
    [[nodiscard]] db_row at(std::size_t index) const& RUVIA_LIFETIMEBOUND {
        return (*this)[index];
    }
    db_row at(std::size_t index) const&& = delete;
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND;
    const_iterator begin() const&& = delete;
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND;
    const_iterator end() const&& = delete;
    [[nodiscard]] db_row front() const& RUVIA_LIFETIMEBOUND;
    db_row front() const&& = delete;
    [[nodiscard]] db_row back() const& RUVIA_LIFETIMEBOUND;
    db_row back() const&& = delete;
    [[nodiscard]] std::span<const std::string> column_names() const& noexcept RUVIA_LIFETIMEBOUND;
    std::span<const std::string> column_names() const&& = delete;

private:
    friend struct detail::db_result_access;

    db_rows() noexcept;

    detail::db_rows_storage storage_;
};

class db_stream_result final {
public:
    db_stream_result(const db_stream_result&) = delete;
    db_stream_result& operator=(const db_stream_result&) = delete;
    // Operations borrow the address-stable state owned by this object, so a
    // move transfers the state without invalidating a cold or running frame.
    db_stream_result(db_stream_result&& other) noexcept;
    db_stream_result& operator=(db_stream_result&&) = delete;
    ~db_stream_result();

    [[nodiscard]] bool active() const noexcept;
    // Available when query_stream() completes, including empty row sets.
    // Names remain valid through reads, EOF and close, until this state dies.
    [[nodiscard]] std::span<const std::string> column_names() const& RUVIA_LIFETIMEBOUND;
    std::span<const std::string> column_names() const&& = delete;
    // Each read returns a lightweight view valid until the next read() or close().
    [[nodiscard]] task<std::optional<db_row>> read(operation_options operation = {}) & RUVIA_LIFETIMEBOUND;
    task<std::optional<db_row>> read(operation_options = {}) && = delete;
    [[nodiscard]] task<void> close(operation_options operation = {}) & RUVIA_LIFETIMEBOUND;
    task<void> close(operation_options = {}) && = delete;

private:
    friend class db_executor;
    template <typename driver_type>
    friend class detail::db_pool;

    // The driver's result handle lives in the pool slot, so the pool alone
    // frees it, including when the stream's deadline expires between reads.
    struct lease_type final {
        lease_type(detail::db_pool_ref_type client, std::size_t slot, operation_options options) noexcept;
        void abort() noexcept;

        detail::db_pool_ref_type client_;
        std::size_t slot_;
        operation_options options_;
    };

    using operation_state_type = detail::db_operation_state<lease_type>;
    using operation_guard_type = detail::db_operation_guard<lease_type>;

    struct state_type final {
        state_type(lease_type lease, std::vector<std::string> column_names);
        std::vector<std::string> column_names_;
        detail::db_rows_storage row_storage_;
        operation_state_type operation_;
    };
    using state_owner_type = std::unique_ptr<state_type>;

    db_stream_result() noexcept = default;
    db_stream_result(detail::db_pool_ref_type client, std::size_t slot, std::vector<std::string> column_names, operation_options options);
    void reset() noexcept;
    void bind_capability_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop);
    void expire_capability() noexcept;
    static task<std::optional<db_row>> read_task(request_io_metrics* io_metrics, detail::db_rows_storage& row_storage, operation_guard_type operation, operation_options operation_value, stop_token request_stop);
    static task<void> close_task(request_io_metrics* io_metrics, detail::db_rows_storage& row_storage, operation_guard_type operation, operation_options operation_value, stop_token request_stop);

    // Declared before state_: the lease token links through it until state_ dies.
    std::unique_ptr<const linked_operation_options> request_link_;
    stop_token request_stop_{};
    state_owner_type state_;
    request_io_metrics* io_metrics_{nullptr};
    ::ruvia::capability_registration<&db_stream_result::expire_capability> registration_;
};

namespace detail {

[[nodiscard]] model_bytes unescape_postgresql_bytea(std::string_view text);

// The public result objects stay backend-neutral. Concrete drivers populate
// their contiguous storage through this internal access point.
struct db_result_access final {
    template <typename entity_type>
    [[nodiscard]] static entity_rows<entity_type> make_entity_rows(std::size_t size) {
        entity_rows<entity_type> result;
        result.reserve(size);
        return result;
    }

    [[nodiscard]] static db_rows make_result() noexcept {
        return db_rows();
    }

    [[nodiscard]] static constexpr db_exec_result make_exec_result(std::uint64_t affected_rows, std::optional<std::uint64_t> last_insert_id = std::nullopt) noexcept {
        return db_exec_result(affected_rows, last_insert_id);
    }

    [[nodiscard]] static db_rows_storage& storage(db_rows& result_value) noexcept {
        return result_value.storage_;
    }

    [[nodiscard]] static const db_rows_storage& storage(const db_rows& result_value) noexcept {
        return result_value.storage_;
    }

    [[nodiscard]] static std::vector<std::string>& column_names(db_rows& result_value) noexcept {
        return result_value.storage_.column_names_;
    }

    static void clear(db_rows& result_value) noexcept {
        result_value.storage_.column_names_.clear();
        result_value.storage_.sorted_columns_.clear();
        result_value.storage_.cells_.clear();
        result_value.storage_.text_arena_.clear();
        result_value.storage_.byte_arena_.clear();
        result_value.storage_.decimals_.clear();
        result_value.storage_.row_count_ = 0;
    }

    static void clear_stream_row(db_rows_storage& storage) noexcept;
    static void finalize_columns(db_rows_storage& storage);
    static void reserve_result(db_rows_storage& storage, std::size_t row_count, std::size_t field_count);
    static void finish_row(db_rows_storage& storage);
    static void set_row_count(db_rows_storage& storage, std::size_t row_count) noexcept {
        storage.row_count_ = row_count;
    }

    static void append_null(db_rows_storage& storage);
    static void append_text(db_rows_storage& storage, std::string_view value);
    static void append_bytes(db_rows_storage& storage, byte_view value);
    static void append_signed(db_rows_storage& storage, std::int64_t value);
    static void append_unsigned(db_rows_storage& storage, std::uint64_t value);
    static void append_double(db_rows_storage& storage, double value);
    static void append_float(db_rows_storage& storage, float value);
    static void append_bool(db_rows_storage& storage, bool value);
    static void append_date(db_rows_storage& storage, civil_date value);
    static void append_timestamp(db_rows_storage& storage, utc_microseconds value, unsigned fractional_digits = 6);
    static void append_uuid(db_rows_storage& storage, byte_view sixteen_bytes);
    static void append_decimal(db_rows_storage& storage, const decimal& value);

    [[nodiscard]] static db_row stream_row(const db_rows_storage& storage) noexcept {
        return db_row(&storage, 0);
    }

    [[nodiscard]] static db_cell_kind cell_kind(const db_field& field) noexcept {
        const auto* slot = field.slot_ptr();
        return slot != nullptr ? slot->kind_ : db_cell_kind::null_value;
    }

    [[nodiscard]] static const db_cell_slot& cell_slot(const db_field& field) {
        const auto* slot = field.slot_ptr();
        if (slot == nullptr) {
            throw conversion_error(conversion_error::code_type::unexpected_null, "database field is NULL");
        }
        return *slot;
    }

    [[nodiscard]] static const db_rows_storage& cell_storage(const db_field& field) noexcept {
        return *field.storage_;
    }

    [[nodiscard]] static db_field single_field(const db_rows& result_value RUVIA_LIFETIMEBOUND) {
        if (result_value.size() != 1) {
            throw conversion_error(conversion_error::code_type::unexpected_row_count, "database scalar query did not return exactly one row");
        }
        const auto row = result_value.front();
        if (row.empty()) {
            throw conversion_error(conversion_error::code_type::missing_column, "database scalar result has no column");
        }
        if (row.size() != 1) {
            throw conversion_error(conversion_error::code_type::invalid_format, "database scalar query returned more than one column");
        }
        return row[std::size_t{0}];
    }
    static db_field single_field(const db_rows&&) = delete;
};

}  // namespace detail

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
