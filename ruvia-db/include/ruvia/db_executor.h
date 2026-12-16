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
#include "ruvia/client_transport_config.h"
#include "ruvia/db_config.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/decimal_text.h"
#include "ruvia/entity_storage.h"
#include "ruvia/event_loop_ref.h"
#include "ruvia/fixed_string.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_value.h"
#include "ruvia/operation_options.h"
#include "ruvia/stop_token.h"
#include "ruvia/task.h"
#include "ruvia/timeout_duration.h"
#include "ruvia/worker_ref.h"
#include "ruvia/worker_services.h"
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
    void collect(std::string_view sql);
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

class db_executor;
class db_transaction;
class db_transaction_operations;
class db_pipeline;
class db_pipeline_result;
class db_statement_runner;
class db_query;
template <typename entity_type>
class db_repository;
template <typename entity_type>
class db_query_builder;
template <typename entity_type>
class db_write_query_builder;
#ifdef RUVIA_ENABLE_REDIS
class redis_executor;
#endif

namespace detail {
class db_client_state;
class db_query_cache_state;
struct db_query_backend;
struct db_query_plan;
[[nodiscard]] db_executor db_from_services(ruvia::const_worker_services services);
[[nodiscard]] db_executor db_from_services(ruvia::const_worker_services services, std::string_view alias);

template <bool with_count>
using db_query_result = std::conditional_t<with_count, std::pair<db_rows, std::uint64_t>, db_rows>;

// The outer scoped operation owns both the driver task and the mapped result.
// Decoding finishes before db_rows releases its backend storage. Scalar and
// column decoders enforce db_mapped_value and construct owning fields in the
// same operation memory domain; raw mappers transfer db_rows itself.
template <typename result_type, typename mapper_type>
task<result_type> map_db_query(task<db_rows> query, mapper_type mapper) {
    auto rows = co_await std::move(query);
    co_return mapper(std::move(rows));
}

inline std::uint64_t db_count_value(const db_rows& rows) {
    if (rows.size() != 1) {
        throw conversion_error(conversion_error::code_type::unexpected_row_count, "database count did not return exactly one row");
    }
    const auto count = rows.front().at("count").as<std::uint64_t>();
    if (!count) {
        throw conversion_error(conversion_error::code_type::unexpected_null, "database count column is NULL");
    }
    return *count;
}

template <typename result_type, typename mapper_type>
task<std::pair<result_type, std::uint64_t>> map_db_query_and_count(task<std::pair<db_rows, std::uint64_t>> query, mapper_type mapper) {
    auto rows = co_await std::move(query);
    co_return std::pair{mapper(std::move(rows.first)), rows.second};
}

// Walking SQL text well enough to tell code from data.
//
// Two callers need the same distinction and got it wrong in the same way when
// each scanned for a single byte: the MariaDB parameter binder looked for '?'
// and the migration validator looks for a statement separator. A quoted
// literal, a quoted identifier and a comment can all contain either byte, and
// treating those occurrences as syntax silently shifts every parameter after
// them onto the wrong slot.
//
// This is deliberately not a SQL parser. It knows exactly the constructs that
// can hide a byte from the scanner -- '...' and "..." literals, `...`
// identifiers, "--"/"#" line comments and block comments -- and steps over each
// one atomically. Anything else advances a single byte.
//
// MariaDB honours backslash escapes inside '...' and "..." runs unless the
// session runs with NO_BACKSLASH_ESCAPES, where a backslash is data and only a
// doubled quote escapes. The two modes disagree on where a literal ending in a
// backslash closes, and scanning with the wrong one can bind a parameter into
// the middle of a later literal, so the parameter binder passes the mode its
// connection reports. Checks without a connection assume the default mode.

[[nodiscard]] inline constexpr bool is_sql_whitespace(char character) noexcept {
    return character == ' ' || character == '\t' || character == '\r' || character == '\n';
}

// MariaDB's lexer peeks at the byte after "--" and sees its terminating NUL at
// the end of the statement, so a final "--" is a comment as well.
[[nodiscard]] inline constexpr bool is_mariadb_double_dash_comment(std::string_view sql, std::size_t index) noexcept {
    if (index + 2 > sql.size() || sql[index] != '-' || sql[index + 1] != '-') {
        return false;
    }
    if (index + 2 == sql.size()) {
        return true;
    }
    const auto byte = static_cast<unsigned char>(sql[index + 2]);
    return byte <= 0x20 || byte == 0x7f;
}

[[nodiscard]] constexpr std::size_t skip_sql_quoted_run(std::string_view sql, std::size_t index, char terminator, bool backslash_escapes) noexcept {
    const auto size = sql.size();
    if (index >= size) {
        return size;
    }

    auto cursor_value = index + 1;
    while (cursor_value < size) {
        const auto character = sql[cursor_value];
        if (backslash_escapes && character == '\\') {
            cursor_value += 2;
            continue;
        }
        if (character == terminator) {
            // A doubled terminator is one escaped terminator byte, not the end
            // of the run: 'a''b', "a""b" and `a``b` are single tokens.
            if (cursor_value + 1 < size && sql[cursor_value + 1] == terminator) {
                cursor_value += 2;
                continue;
            }
            return cursor_value + 1;
        }
        ++cursor_value;
    }
    return size;
}

[[nodiscard]] constexpr std::size_t skip_sql_line_comment(std::string_view sql, std::size_t start, bool carriage_return_ends_comment) noexcept {
    auto cursor_value = start;
    while (cursor_value < sql.size() && sql[cursor_value] != '\n' && (!carriage_return_ends_comment || sql[cursor_value] != '\r')) {
        ++cursor_value;
    }
    return cursor_value < sql.size() ? cursor_value + 1 : sql.size();
}

[[nodiscard]] constexpr std::size_t skip_sql_block_comment(std::string_view sql, std::size_t index) noexcept {
    auto cursor_value = index + 2;
    while (cursor_value + 1 < sql.size()) {
        if (sql[cursor_value] == '*' && sql[cursor_value + 1] == '/') {
            return cursor_value + 2;
        }
        ++cursor_value;
    }
    return sql.size();
}

[[nodiscard]] constexpr std::size_t skip_postgresql_block_comment(std::string_view sql, std::size_t index) noexcept {
    std::size_t depth = 1;
    auto cursor_value = index + 2;
    while (cursor_value + 1 < sql.size()) {
        if (sql[cursor_value] == '/' && sql[cursor_value + 1] == '*') {
            ++depth;
            cursor_value += 2;
        } else if (sql[cursor_value] == '*' && sql[cursor_value + 1] == '/') {
            cursor_value += 2;
            if (--depth == 0) {
                return cursor_value;
            }
        } else {
            ++cursor_value;
        }
    }
    return sql.size();
}

// The index just past the construct starting at `index`. For an ordinary byte
// that is `index + 1`; for a literal, identifier or comment it is the first
// index after its terminator, or `sql.size()` when the construct is unclosed.
[[nodiscard]] constexpr std::size_t skip_mariadb_sql_atom(std::string_view sql, std::size_t index, bool backslash_escapes) noexcept {
    const auto size = sql.size();
    if (index >= size) {
        return size;
    }

    switch (sql[index]) {
        case '\'':
        case '"':
            return skip_sql_quoted_run(sql, index, sql[index], backslash_escapes);
        case '`':
            return skip_sql_quoted_run(sql, index, '`', false);
        case '#':
            // MariaDB's second line-comment introducer. PostgreSQL has no '#'
            // comment and uses skip_postgresql_sql_atom() instead.
            return skip_sql_line_comment(sql, index + 1, false);
        case '-':
            // MySQL/MariaDB accept "--" as a line-comment introducer only when
            // the second dash is followed by whitespace or a control byte.
            // Otherwise expressions such as "balance--1" and placeholders such
            // as "--?" stay statement-level SQL.
            if (is_mariadb_double_dash_comment(sql, index)) {
                return skip_sql_line_comment(sql, index + 2, false);
            }
            return index + 1;
        case '/':
            if (index + 1 < size && sql[index + 1] == '*') {
                return skip_sql_block_comment(sql, index);
            }
            return index + 1;
        default:
            return index + 1;
    }
}

[[nodiscard]] constexpr bool is_postgresql_dollar_tag_start(char character) noexcept {
    const auto byte = static_cast<unsigned char>(character);
    return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') || byte == '_' || byte >= 0x80;
}

[[nodiscard]] constexpr bool is_postgresql_dollar_tag_continue(char character) noexcept {
    const auto byte = static_cast<unsigned char>(character);
    return is_postgresql_dollar_tag_start(character) || (byte >= '0' && byte <= '9');
}

// PostgreSQL dollar-quoted strings are opaque SQL data just like ordinary
// string literals, but their delimiter is either $$ or $tag$. Keep this scan
// separate from skip_mariadb_sql_atom(): MariaDB's '?' binder shares that generic helper
// and must not treat its ordinary '$' identifiers as quoted strings.
[[nodiscard]] constexpr std::size_t skip_postgresql_dollar_quoted_atom(std::string_view sql, std::size_t index) noexcept {
    const auto size = sql.size();
    if (index >= size || sql[index] != '$') {
        return index < size ? index + 1 : size;
    }

    auto delimiter_end = index + 1;
    if (delimiter_end >= size) {
        return size;
    }
    if (sql[delimiter_end] != '$') {
        if (!is_postgresql_dollar_tag_start(sql[delimiter_end])) {
            return index + 1;
        }
        ++delimiter_end;
        while (delimiter_end < size && is_postgresql_dollar_tag_continue(sql[delimiter_end])) {
            ++delimiter_end;
        }
        if (delimiter_end >= size || sql[delimiter_end] != '$') {
            return index + 1;
        }
    }

    const auto delimiter = sql.substr(index, delimiter_end - index + 1);
    const auto closing = sql.find(delimiter, delimiter_end + 1);
    return closing == std::string_view::npos ? size : closing + delimiter.size();
}

[[nodiscard]] constexpr bool is_postgresql_identifier_continue(char character) noexcept {
    const auto byte = static_cast<unsigned char>(character);
    return is_postgresql_dollar_tag_continue(character) || byte == '$';
}

[[nodiscard]] constexpr bool has_postgresql_escape_string_prefix(std::string_view sql, std::size_t index) noexcept {
    if (index + 1 >= sql.size() || (sql[index] != 'E' && sql[index] != 'e') || sql[index + 1] != '\'') {
        return false;
    }
    return index == 0 || !is_postgresql_identifier_continue(sql[index - 1]);
}

// PostgreSQL differs from MariaDB in the constructs that can hide a statement
// separator: ordinary strings and quoted identifiers use doubled delimiters,
// not backslash escapes, and '#' is an operator byte rather than a comment
// opener. Escape strings keep the explicit E'...' backslash rule.
[[nodiscard]] constexpr std::size_t skip_postgresql_sql_atom(std::string_view sql, std::size_t index) noexcept {
    const auto size = sql.size();
    if (index >= size) {
        return size;
    }

    if (has_postgresql_escape_string_prefix(sql, index)) {
        return skip_sql_quoted_run(sql, index + 1, '\'', true);
    }
    // In PostgreSQL an unquoted identifier may contain '$'. A would-be
    // delimiter immediately after an identifier byte is part of that name,
    // not the start of a dollar-quoted string.
    if (sql[index] == '$' && (index == 0 || !is_postgresql_identifier_continue(sql[index - 1]))) {
        const auto next_value = skip_postgresql_dollar_quoted_atom(sql, index);
        if (next_value != index + 1) {
            return next_value;
        }
    }

    switch (sql[index]) {
        case '\'':
        case '"':
            return skip_sql_quoted_run(sql, index, sql[index], false);
        case '`':
            // PostgreSQL does not use backtick identifiers, but stepping over a
            // MariaDB-style quoted identifier keeps backend-specific migrations
            // from being rejected just because an otherwise opaque identifier
            // contains the wanted byte.
            return skip_sql_quoted_run(sql, index, '`', false);
        case '-':
            if (index + 1 < size && sql[index + 1] == '-') {
                return skip_sql_line_comment(sql, index + 2, true);
            }
            return index + 1;
        case '/':
            if (index + 1 < size && sql[index + 1] == '*') {
                return skip_postgresql_block_comment(sql, index);
            }
            return index + 1;
        default:
            return index + 1;
    }
}

struct db_sql_parameter_count final {
    std::size_t count_{0};
    bool valid_{true};
};

// Count MariaDB slots, or PostgreSQL's highest numbered parameter. Repeated
// PostgreSQL references bind the same value; '?' remains a PostgreSQL operator.
// This checks the binding contract, not SQL grammar or schema correctness.
[[nodiscard]] constexpr db_sql_parameter_count count_db_sql_parameters(std::string_view sql, db_driver driver) noexcept {
    db_sql_parameter_count result;
    if (driver != db_driver::mariadb && driver != db_driver::postgresql) {
        return {0, false};
    }
    for (std::size_t index = 0; index < sql.size();) {
        if (sql[index] == '\0') {
            return {0, false};
        }
        const auto next_value = driver == db_driver::mariadb ? skip_mariadb_sql_atom(sql, index, true) : skip_postgresql_sql_atom(sql, index);
        if (next_value != index + 1) {
            index = next_value;
            continue;
        }
        if (driver == db_driver::mariadb) {
            result.count_ += sql[index] == '?';
            ++index;
            continue;
        }
        if (sql[index] == '$' && index + 1 < sql.size() && sql[index + 1] >= '0' && sql[index + 1] <= '9') {
            std::size_t number = 0;
            ++index;
            while (index < sql.size() && sql[index] >= '0' && sql[index] <= '9') {
                const auto digit = static_cast<unsigned>(sql[index++] - '0');
                if (number > ((std::numeric_limits<std::size_t>::max)() - digit) / 10) {
                    return {0, false};
                }
                number = number * 10 + digit;
            }
            if (number == 0) {
                return {0, false};
            }
            if (number > result.count_) {
                result.count_ = number;
            }
            continue;
        }
        // Unquoted identifiers can contain '$'; account$1 is not a parameter.
        if (is_postgresql_dollar_tag_start(sql[index]) || static_cast<unsigned char>(sql[index]) >= 0x80) {
            do {
                ++index;
            } while (index < sql.size() && (is_postgresql_identifier_continue(sql[index]) || static_cast<unsigned char>(sql[index]) >= 0x80));
        } else {
            ++index;
        }
    }
    return result;
}

template <fixed_string sql, db_driver driver, std::size_t parameter_count>
void validate_db_sql_literal(db_driver actual_driver) {
    static_assert(driver == db_driver::unspecified || driver == db_driver::mariadb || driver == db_driver::postgresql, "SQL literal requires a valid database driver");
    static_assert(sql.view().find('\0') == std::string_view::npos, "SQL literal must not contain NUL bytes");
    if constexpr (driver == db_driver::unspecified) {
        constexpr auto mariadb_result = count_db_sql_parameters(sql.view(), db_driver::mariadb);
        constexpr auto postgresql_result = count_db_sql_parameters(sql.view(), db_driver::postgresql);
        constexpr bool has_mariadb = mariadb_result.count_ > 0;
        constexpr bool has_postgresql = postgresql_result.count_ > 0 || !postgresql_result.valid_;
        static_assert(!(has_mariadb && has_postgresql), "SQL literal with both '?' and '$n' requires an explicit database driver");
        if constexpr (has_postgresql) {
            static_assert(postgresql_result.valid_, "SQL literal contains an invalid parameter index");
            static_assert(postgresql_result.count_ == parameter_count, "SQL placeholder count does not match the number of arguments");
            if (actual_driver != db_driver::postgresql) {
                throw std::invalid_argument("SQL literal dialect does not match the database driver");
            }
        } else if constexpr (has_mariadb) {
            static_assert(mariadb_result.valid_, "SQL literal contains an invalid parameter index");
            static_assert(mariadb_result.count_ == parameter_count, "SQL placeholder count does not match the number of arguments");
            if (actual_driver != db_driver::mariadb) {
                throw std::invalid_argument("SQL literal dialect does not match the database driver");
            }
        } else {
            static_assert(parameter_count == 0, "SQL placeholder count does not match the number of arguments");
            if (actual_driver != db_driver::mariadb && actual_driver != db_driver::postgresql) {
                throw std::invalid_argument("SQL literal dialect does not match the database driver");
            }
        }
    } else {
        constexpr auto result_value = count_db_sql_parameters(sql.view(), driver);
        static_assert(result_value.valid_, "SQL literal contains an invalid parameter index");
        static_assert(result_value.count_ == parameter_count, "SQL placeholder count does not match the number of arguments");
        if (actual_driver != driver) {
            throw std::invalid_argument("SQL literal dialect does not match the database driver");
        }
    }
}

template <typename t_type>
struct db_task_result_traits {
    static constexpr bool is_task = false;
};

template <typename result_type>
struct db_task_result_traits<task<result_type>> {
    static constexpr bool is_task = true;
    using value_type = result_type;
};

}  // namespace detail

// Pooled executors and option views are copyable command capabilities. A
// transaction itself owns the lease and only admits mutable lvalue calls.
template <typename surface_type>
concept db_copyable_surface = std::same_as<surface_type, db_executor> || std::same_as<surface_type, db_transaction_operations>;

template <typename fn_type>
concept db_savepoint_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&> &&
    detail::db_task_result_traits<std::invoke_result_t<fn_type&>>::is_task;

template <db_savepoint_callback fn_type>
using db_savepoint_result_t = typename detail::db_task_result_traits<std::invoke_result_t<fn_type&>>::value_type;

template <typename fn_type>
concept db_transaction_callback =
    std::move_constructible<fn_type> &&
    std::invocable<fn_type&, db_transaction&> &&
    detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_transaction&>>::is_task;

template <db_transaction_callback fn_type>
using db_transaction_result_t = typename detail::db_task_result_traits<std::invoke_result_t<fn_type&, db_transaction&>>::value_type;

// The single SQL command surface of pooled executors, owned transactions and
// their borrowed operation-option views.
//
// Every entry validates the SQL and clones its parameters into the statement
// before it returns -- never inside the returned operation -- so argument
// temporaries only have to outlive the call, not the operation awaited
// afterwards.
//
// Copyable capabilities admit const references and temporary views. The
// transaction owner itself only admits mutable lvalues: every operation
// borrows its address-stable state, never the temporary command view.
template <typename surface_type>
class db_command_set {
public:
    // Compiles and owns SQL and bound values before returning the cold task.
    // Pooled reads honor query cache policy; transactions reject cached queries.
    [[nodiscard]] task<db_rows> query(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const&
        requires db_copyable_surface<surface_type>
    {
        return surface().registration_.attach(surface().query_task(query, policy));
    }
    [[nodiscard]] task<db_rows> query(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return surface().registration_.attach(surface().query_task(query, {}, policy));
    }
    task<db_rows> query(const db_query&, std::optional<db_statement_policy> = std::nullopt) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    [[nodiscard]] task<db_exec_result> execute(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const&
        requires db_copyable_surface<surface_type>
    {
        return execute_query(surface(), query, policy);
    }
    [[nodiscard]] task<db_exec_result> execute(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return execute_query(surface(), query, policy);
    }
    task<db_exec_result> execute(const db_query&, std::optional<db_statement_policy> = std::nullopt) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    // The count statement returns one non-NULL uint64-compatible "count" column.
    // Both statements share the operation deadline and transaction lease.
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const&
        requires db_copyable_surface<surface_type>
    {
        return surface().registration_.attach(surface().query_and_count_task(query, count));
    }
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return surface().registration_.attach(surface().query_and_count_task(query, count));
    }
    task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query&, const db_query&) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;

    [[nodiscard]] task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) const&
        requires db_copyable_surface<surface_type>
    {
        return query_statement(surface(), sql, params, surface().statement_policy_);
    }
    [[nodiscard]] task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return query_statement(surface(), sql, params, surface().statement_policy_);
    }
    task<db_rows> query(std::string_view, std::span<const db_value> = {}) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    [[nodiscard]] task<db_rows> query(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) const&
        requires db_copyable_surface<surface_type>
    {
        return query_statement(surface(), sql, params, policy);
    }
    [[nodiscard]] task<db_rows> query(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return query_statement(surface(), sql, params, policy);
    }
    task<db_rows> query(std::string_view, db_statement_policy, std::span<const db_value> = {}) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    task<db_rows> query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const& = delete;
    task<db_rows> query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;

    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) const&
        requires db_copyable_surface<surface_type>
    {
        return execute_statement(surface(), sql, params, surface().statement_policy_);
    }
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return execute_statement(surface(), sql, params, surface().statement_policy_);
    }
    task<db_exec_result> execute(std::string_view, std::span<const db_value> = {}) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) const&
        requires db_copyable_surface<surface_type>
    {
        return execute_statement(surface(), sql, params, policy);
    }
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND
        requires(!db_copyable_surface<surface_type>)
    {
        return execute_statement(surface(), sql, params, policy);
    }
    task<db_exec_result> execute(std::string_view, db_statement_policy, std::span<const db_value> = {}) &&
        requires(!db_copyable_surface<surface_type>)
    = delete;
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const& = delete;
    task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;

    // Bound parameters as ordinary arguments: query(sql, id, name). A caller
    // that already holds a contiguous parameter sequence passes it as a span
    // instead; a span cannot construct a db_value, so it never reaches here.
    template <typename... params_type>
        requires db_copyable_surface<surface_type> && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    task<db_rows> query(std::string_view, params_type&&...) && = delete;
    template <typename... params_type>
        requires db_copyable_surface<surface_type> && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, db_statement_policy policy, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values), policy);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values), policy);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    task<db_rows> query(std::string_view, db_statement_policy, params_type&&...) && = delete;

    template <typename... params_type>
        requires db_copyable_surface<surface_type> && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values), surface().statement_policy_);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    task<db_exec_result> execute(std::string_view, params_type&&...) && = delete;
    template <typename... params_type>
        requires db_copyable_surface<surface_type> && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values), policy);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values), policy);
    }
    template <typename... params_type>
        requires(!db_copyable_surface<surface_type>) && db_parameter_pack<params_type...>
    task<db_exec_result> execute(std::string_view, db_statement_policy, params_type&&...) && = delete;

    // SQL literal checked at compile time: query<"SELECT ... WHERE id = ?">(id).
    // The placeholder count must equal the argument count. With the default
    // db_driver::unspecified the dialect follows the placeholders ('?' is
    // MariaDB, '$n' PostgreSQL) and a literal mixing both needs an explicit
    // driver. A dialect other than the connection's throws std::invalid_argument.
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires db_copyable_surface<surface_type> && (db_parameter<params_type> && ...)
    [[nodiscard]] task<db_rows> query(params_type&&... params) const& {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return query(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!db_copyable_surface<surface_type>) && (db_parameter<params_type> && ...)
    [[nodiscard]] task<db_rows> query(params_type&&... params) & RUVIA_LIFETIMEBOUND {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return query(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!db_copyable_surface<surface_type>) && (db_parameter<params_type> && ...)
    task<db_rows> query(params_type&&...) && = delete;

    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires db_copyable_surface<surface_type> && (db_parameter<params_type> && ...)
    [[nodiscard]] task<db_exec_result> execute(params_type&&... params) const& {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return execute(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!db_copyable_surface<surface_type>) && (db_parameter<params_type> && ...)
    [[nodiscard]] task<db_exec_result> execute(params_type&&... params) & RUVIA_LIFETIMEBOUND {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return execute(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!db_copyable_surface<surface_type>) && (db_parameter<params_type> && ...)
    task<db_exec_result> execute(params_type&&...) && = delete;

protected:
    db_command_set() noexcept = default;
    db_command_set(const db_command_set&) noexcept = default;
    db_command_set(db_command_set&&) noexcept = default;
    db_command_set& operator=(const db_command_set&) noexcept = default;
    db_command_set& operator=(db_command_set&&) noexcept = default;
    ~db_command_set() = default;

private:
    friend class db_statement_runner;

    // Copyable capabilities are read through const; only their transaction
    // target claims the single-operation state and connection. Each supplies
    // query_driver(), start_query(), start_execute(), query_task(),
    // query_and_count_task() and its capability registration.
    using surface_reference = std::conditional_t<db_copyable_surface<surface_type>, const surface_type&, surface_type&>;
    [[nodiscard]] surface_reference surface() const& noexcept
        requires db_copyable_surface<surface_type>
    {
        return static_cast<surface_reference>(*this);
    }
    [[nodiscard]] surface_reference surface() & noexcept
        requires(!db_copyable_surface<surface_type>)
    {
        return static_cast<surface_reference>(*this);
    }
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params, db_statement_policy policy);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params, db_statement_policy policy);
    // Compiled db_query that returns no rows.
    [[nodiscard]] static task<db_exec_result> execute_query(surface_reference receiver, const db_query& query, std::optional<db_statement_policy> policy);
};

namespace detail {
struct db_executor_access;
struct db_pipeline_command final {
    std::string sql_{};
    std::vector<db_value> params_{};
    bool returns_rows_{false};
    db_statement_policy policy_{db_statement_policy::cached};
    std::vector<std::string> precomputed_write_tags_{};
    bool has_precomputed_write_effects_{false};
    bool precomputed_wildcard_write_{false};
};
}  // namespace detail

// Statement and completion operations are lazy. Inputs are owned before the
// entry returns, so cold operations may be prepared while a statement runs.
// Only starting overlapping operations throws std::logic_error; that rejected
// operation does not abort the statement already holding the transaction.
//
// The transaction holds its connection under db_config::transaction_timeout_,
// counted from in_transaction() holding the connection, including the time
// between operations. Each operation runs under the earlier of its own
// deadline and the remaining transaction time. Once that has passed while no
// operation runs, the connection is closed, so the server rolls back and
// releases the transaction's locks; the next operation (commit() and
// rollback() included) fails with backend_error_code::timeout and ends the
// transaction.
//
// Because an open transaction exclusively pins a Worker-local DB pool slot,
// transaction callbacks MUST NOT await external remote network I/O (HTTP,
// Redis, RPC) or re-enter the same-alias outer db_executor; cached queries
// (.cache(...) / db_find_options::cache_) are rejected with std::logic_error,
// and query-cache invalidation for writes (including implicit MariaDB DDL
// commits) runs only after the DB pool slot has been released or closed.
class db_transaction final : public db_command_set<db_transaction> {
public:
    db_transaction(const db_transaction&) = delete;
    db_transaction& operator=(const db_transaction&) = delete;
    // Operations borrow the address-stable state owned by this object, so a
    // move transfers the state without invalidating a cold or running frame.
    db_transaction(db_transaction&& other) noexcept;
    db_transaction& operator=(db_transaction&&) = delete;
    ~db_transaction();

    [[nodiscard]] bool active() const noexcept;

    // 仅借用事务；视图、repository 和冷任务都不得超过此对象的生命周期。
    [[nodiscard]] db_transaction_operations with_options(operation_options options) & RUVIA_LIFETIMEBOUND;
    db_transaction_operations with_options(operation_options) && = delete;

    [[nodiscard]] db_transaction_operations with_statement_policy(db_statement_policy policy) & RUVIA_LIFETIMEBOUND;
    db_transaction_operations with_statement_policy(db_statement_policy) && = delete;

    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    db_pipeline pipeline(operation_options = {}) && = delete;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() & RUVIA_LIFETIMEBOUND;
    template <typename entity_type>
    db_repository<entity_type> repository() && = delete;

    [[nodiscard]] task<void> commit(operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> commit(operation_options = {}) && = delete;
    [[nodiscard]] task<void> rollback(operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> rollback(operation_options = {}) && = delete;
    [[nodiscard]] task<void> savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> savepoint(std::string_view, operation_options = {}) && = delete;
    [[nodiscard]] task<void> rollback_to_savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> rollback_to_savepoint(std::string_view, operation_options = {}) && = delete;
    [[nodiscard]] task<void> release_savepoint(std::string_view name, operation_options options = {}) & RUVIA_LIFETIMEBOUND;
    task<void> release_savepoint(std::string_view, operation_options = {}) && = delete;

    // Runs `fn()` inside a named savepoint under a single deadline resolved at
    // entry. On failure, if the connection remains active, rollback and release
    // use the outer transaction's remaining budget and stop token, not any
    // enclosing savepoint's local options. The original failure is rethrown.
    template <db_savepoint_callback fn_type>
    [[nodiscard]] task<db_savepoint_result_t<fn_type>> in_savepoint(std::string_view name, fn_type fn, operation_options options = {}) & RUVIA_LIFETIMEBOUND {
        validate_savepoint_entry(name);
        return registration_.attach(run_in_savepoint<fn_type, db_savepoint_result_t<fn_type>>(*state_, operation_guard_type(state_->operation_), std::string(name), std::move(fn), std::move(options)));
    }
    template <db_savepoint_callback fn_type>
    task<db_savepoint_result_t<fn_type>> in_savepoint(std::string_view, fn_type, operation_options = {}) && = delete;

private:
    friend class db_executor;
    friend class db_command_set<db_transaction>;
    friend class db_transaction_operations;
    friend class db_pipeline;
    friend class db_statement_runner;
    friend class pg_transaction;

    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] task<db_rows> start_query(std::string sql, std::vector<db_value> params, db_statement_policy policy, operation_options options = {});
    [[nodiscard]] task<db_exec_result> start_execute(std::string sql, std::vector<db_value> params, db_statement_policy policy, operation_options options = {});
    [[nodiscard]] task<db_rows> query_task(const db_query& query, operation_options options = {}, std::optional<db_statement_policy> policy = std::nullopt);
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count, operation_options options = {}, std::optional<db_statement_policy> policy = std::nullopt);
    template <typename driver_type>
    friend class detail::db_pool;

    struct lease_type final {
        lease_type(detail::db_pool_ref_type client, std::size_t slot, operation_options options, detail::db_query_cache_state* cache = nullptr) noexcept;
        void abort() noexcept;
        void schedule_rollback_cleanup() noexcept;

        detail::db_pool_ref_type client_;
        std::size_t slot_;
        operation_options options_;
        std::vector<std::string> savepoints_{};
        detail::db_write_set writes_;
        detail::db_write_set committed_writes_{};
        detail::db_query_cache_state* cache_{nullptr};
    };

    using operation_state_type = detail::db_operation_state<lease_type>;
    using operation_guard_type = detail::db_operation_guard<lease_type>;

    struct savepoint_scope_options final {
        const savepoint_scope_options* parent_{nullptr};
        std::optional<operation_timeout> timeout_{};
        stop_token stop_token_{};
    };

    struct state_type final {
        state_type(db_transaction& owner, lease_type lease) noexcept :
            owner_(&owner),
            operation_(std::move(lease)) {}

        db_transaction* owner_;
        operation_state_type operation_;
        const savepoint_scope_options* active_savepoint_scope_{nullptr};
    };

    struct savepoint_scope_guard final {
        savepoint_scope_guard(state_type& state, std::optional<operation_timeout> timeout, stop_token stop) noexcept :
            state_(state),
            frame_{.parent_ = state.active_savepoint_scope_, .timeout_ = std::move(timeout), .stop_token_ = std::move(stop)} {
            state_.active_savepoint_scope_ = &frame_;
        }
        savepoint_scope_guard(const savepoint_scope_guard&) = delete;
        savepoint_scope_guard& operator=(const savepoint_scope_guard&) = delete;
        ~savepoint_scope_guard() {
            state_.active_savepoint_scope_ = frame_.parent_;
        }

        state_type& state_;
        savepoint_scope_options frame_;
    };

    using state_owner_type = std::shared_ptr<state_type>;

    enum class savepoint_op : std::uint8_t {
        none,
        create,
        rollback_to,
        release,
    };

    enum class statement_context : std::uint8_t {
        attached,
        scoped,
        savepoint_recovery,
    };

    db_transaction(detail::db_pool_ref_type client, std::size_t slot, operation_options options, detail::db_query_cache_state* cache, db_statement_policy default_policy = db_statement_policy::cached);
    [[nodiscard]] task<void> commit_in_scope(operation_options options = {});
    [[nodiscard]] task<void> rollback_in_scope(operation_options options = {});
    [[nodiscard]] task<void> savepoint_in_scope(std::string_view name, operation_options options = {});
    [[nodiscard]] task<void> release_savepoint_in_scope(std::string_view name);
    [[nodiscard]] static task<void> recover_savepoint(state_type& state, std::string_view name);
    [[nodiscard]] static std::optional<task<void>> retire_after_savepoint_failure(state_type& state, operation_guard_type& operation, std::exception_ptr failure);
    void validate_savepoint_entry(std::string_view name) const;
    template <bool commit_lease>
    [[nodiscard]] task<void> start_finish(operation_options options, bool attach_to_scope);
    template <typename result_type, bool exec_statement>
    task<result_type> run_statement(std::string sql, std::vector<db_value> params, db_statement_policy policy, operation_options options = {}, savepoint_op sp_op = savepoint_op::none, std::string savepoint_name = {}, statement_context context = statement_context::attached);
    // `io_metrics` is the request's counter block, or null outside a request.
    template <typename result_type, bool exec_statement>
    static task<result_type> statement_task(state_type& state, std::string sql, std::vector<db_value> params, db_statement_policy policy, request_io_metrics* io_metrics, operation_guard_type operation, operation_options options, stop_token request_stop, savepoint_op sp_op, std::string savepoint_name, statement_context context);
    template <bool commit_lease>
    static task<void> finish_task(state_type& state, request_io_metrics* io_metrics, operation_guard_type operation, operation_options options, stop_token request_stop);
    static task<std::vector<db_pipeline_result>> pipeline_task(std::weak_ptr<state_type> transaction, std::vector<detail::db_pipeline_command> commands, operation_options options);
    // A command naming one identifier: SAVEPOINT, RELEASE, CLOSE and the like.
    task<void> run_identifier_command(std::string_view prefix, std::string_view name, operation_options options, savepoint_op sp_op = savepoint_op::none, statement_context context = statement_context::attached);
    template <typename fn_type, typename result_type>
    static task<result_type> run_in_savepoint(state_type& state, operation_guard_type pending, std::string name, fn_type fn, operation_options options) {
        // Keep the state borrowed across the callback without taking its
        // operation right: the callback can move the owner and run statements.
        operation_guard_type borrow(std::move(pending));
        const operation_deadline sp_deadline(options.timeout_);
        const auto resolved_timeout = sp_deadline.timeout();
        co_await state.owner_->savepoint_in_scope(name, operation_options{.timeout_ = resolved_timeout, .stop_token_ = options.stop_token_});
        std::exception_ptr failure;
        {
            savepoint_scope_guard scope_guard(state, resolved_timeout, std::move(options.stop_token_));
            try {
                if constexpr (std::is_void_v<result_type>) {
                    co_await std::invoke(fn);
                    if (state.operation_.active()) {
                        co_await state.owner_->release_savepoint_in_scope(name);
                    }
                    co_return;
                } else {
                    auto result = co_await std::invoke(fn);
                    if (state.operation_.active()) {
                        co_await state.owner_->release_savepoint_in_scope(name);
                    }
                    co_return result;
                }
            } catch (...) {
                failure = std::current_exception();
            }
        }
        if (state.operation_.active()) {
            bool recovered = false;
            try {
                co_await recover_savepoint(state, name);
                recovered = true;
            } catch (...) {
                // Preserve the callback or RELEASE failure, not the recovery error.
            }
            if (!recovered && state.operation_.active()) {
                if (auto cleanup = retire_after_savepoint_failure(state, borrow, failure)) {
                    co_await std::move(*cleanup);
                }
            }
        }
        std::rethrow_exception(failure);
    }
    void require_postgresql_transaction(std::string_view feature) const;
    template <typename result_type>
    task<result_type> run_advisory_lock(std::string_view sql, std::span<const db_value> params, operation_options options);
    void reset() noexcept;
    void bind_capability_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop);
    void expire_capability() noexcept;

    [[nodiscard]] detail::db_query_backend query_backend(const lease_type& lease) const;
    template <bool with_count>
    static task<detail::db_query_result<with_count>> query_plan_prepared(state_type& state, detail::db_query_plan plan, detail::db_query_backend backend, operation_guard_type operation, operation_options options, stop_token request_stop, db_statement_policy policy);
    // Declared before state_: the lease token links through it until state_ dies.
    std::unique_ptr<const linked_operation_options> request_link_;
    state_owner_type state_;
    request_io_metrics* io_metrics_{nullptr};
    stop_token request_stop_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
    std::size_t option_borrows_{0};
    ::ruvia::capability_registration<&db_transaction::expire_capability> registration_;
};

// 复制只登记借用并复制选项，不复制连接租约。视图存活时不可移动或销毁事务；
// repository/builder 按值保存视图，返回的冷任务只借用事务而不借用视图。
class db_transaction_operations final : public db_command_set<db_transaction_operations> {
public:
    db_transaction_operations(const db_transaction_operations& other) noexcept :
        transaction_(other.transaction_),
        options_(other.options_),
        statement_policy_(other.statement_policy_),
        registration_(other.registration_) {
        ++transaction_->option_borrows_;
    }
    db_transaction_operations& operator=(const db_transaction_operations&) = delete;
    ~db_transaction_operations() {
        --transaction_->option_borrows_;
    }
    [[nodiscard]] db_transaction_operations with_options(operation_options options) const {
        registration_.require_active();
        return db_transaction_operations(*transaction_, override_operation_options(options_, std::move(options)), statement_policy_);
    }
    [[nodiscard]] db_transaction_operations with_statement_policy(db_statement_policy policy) const {
        registration_.require_active();
        return db_transaction_operations(*transaction_, options_, policy);
    }
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) const;
    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

private:
    friend class db_transaction;
    friend class db_command_set<db_transaction_operations>;
    friend class db_statement_runner;
    friend class pg_transaction;

    db_transaction_operations(db_transaction& transaction, operation_options options, db_statement_policy policy) noexcept :
        transaction_(&transaction),
        options_(std::move(options)),
        statement_policy_(policy),
        registration_(transaction.registration_) {
        ++transaction_->option_borrows_;
    }
    [[nodiscard]] db_driver query_driver() const {
        return transaction_->query_driver();
    }
    [[nodiscard]] task<db_rows> start_query(std::string sql, std::vector<db_value> params, db_statement_policy policy) const {
        return transaction_->start_query(std::move(sql), std::move(params), policy, options_);
    }
    [[nodiscard]] task<db_exec_result> start_execute(std::string sql, std::vector<db_value> params, db_statement_policy policy) const {
        return transaction_->start_execute(std::move(sql), std::move(params), policy, options_);
    }
    [[nodiscard]] task<db_rows> query_task(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const {
        return transaction_->query_task(query, options_, policy.value_or(statement_policy_));
    }
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count) const {
        return transaction_->query_and_count_task(query, count, options_, statement_policy_);
    }

    db_transaction* transaction_;
    operation_options options_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
    ::ruvia::capability_registration<&db_transaction::expire_capability>& registration_;
};

class db_query_result_cache final {
public:
    db_query_result_cache(const db_query_result_cache& other) noexcept;
    db_query_result_cache& operator=(const db_query_result_cache&) = delete;
    // Removes the entries cached under each id passed to cache(), including the
    // get_first/get_exists/get_count results a repository builder derived from it.
    // Both ids and tags are consumed before returning the cold task.
    [[nodiscard]] task<void> remove(std::span<const std::string_view> ids) const;
    template <typename... ids_type>
        requires(sizeof...(ids_type) > 0 && (std::convertible_to<ids_type&&, std::string_view> && ...))
    [[nodiscard]] task<void> remove(ids_type&&... ids) const {
        const std::string_view views[]{std::string_view(ids)...};
        return remove(std::span<const std::string_view>(views));
    }
    task<void> remove(std::initializer_list<std::string_view>) const = delete;
    [[nodiscard]] task<void> invalidate_tags(std::span<const std::string_view> tags) const;
    template <typename... tags_type>
        requires(sizeof...(tags_type) > 0 && (std::convertible_to<tags_type&&, std::string_view> && ...))
    [[nodiscard]] task<void> invalidate_tags(tags_type&&... tags) const {
        const std::string_view views[]{std::string_view(tags)...};
        return invalidate_tags(std::span<const std::string_view>(views));
    }
    task<void> invalidate_tags(std::initializer_list<std::string_view>) const = delete;
    [[nodiscard]] task<void> clear() const;

private:
    friend class db_executor;
    db_query_result_cache(detail::db_query_cache_state& state_value, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) noexcept;
    void expire_capability() noexcept;
    detail::db_query_cache_state* state_;
    request_io_metrics* io_metrics_;
    operation_options options_;
    stop_token request_stop_;
    ::ruvia::capability_registration<&db_query_result_cache::expire_capability> registration_;
};

class db_executor final : public db_command_set<db_executor> {
public:
    db_executor(const db_executor& other) noexcept;
    db_executor& operator=(const db_executor&) = delete;

    // Inherits an empty token; a supplied state replaces user cancellation.
    // Timeout can only tighten. Accumulate with linked_operation_options. A
    // request-bound handle links the request's cancellation into every
    // operation; with_options() cannot replace it.
    [[nodiscard]] db_executor with_options(operation_options options) const;
    [[nodiscard]] db_executor with_statement_policy(db_statement_policy policy) const;
    [[nodiscard]] db_statement_policy statement_policy() const noexcept {
        return statement_policy_;
    }
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] db_query_result_cache query_result_cache() const;
    [[nodiscard]] db_pipeline pipeline(operation_options options = {}) const;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, std::span<const db_value> params = {}) const;
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) const;
    task<db_stream_result> query_stream(std::string_view sql, std::initializer_list<db_value> params) const = delete;
    task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) const = delete;
    // The variadic and compile-time-checked forms of db_command_set, for a
    // streamed result.
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] task<db_stream_result> query_stream(params_type&&... params) const {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(query_driver());
        return query_stream(sql.view(), std::forward<params_type>(params)...);
    }

    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, params_type&&... params) const {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_stream_owned(sql, statement_policy_, std::span<db_value>(values));
    }

    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, db_statement_policy policy, params_type&&... params) const {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_stream_owned(sql, policy, std::span<db_value>(values));
    }

    // Single transaction entrypoint. Runs `fn(tx)` inside a newly opened
    // transaction, committing automatically if `tx` remains active when `fn`
    // returns, rolling back if `fn` throws, and optionally retrying with
    // Full-Jitter exponential backoff on `db_error_kind::serialization_failure`
    // or `db_error_kind::deadlock_detected`.
    //
    // `fn(tx)` holds a Worker-local DB pool slot for the transaction's duration
    // and MUST NOT await external remote network I/O (HTTP, Redis, RPC) or
    // re-enter the same-alias outer `db_executor`.
    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, db_transaction_options options = {}) const {
        registration_.require_active();
        validate_transaction_options(options);
        return registration_.attach(run_in_transaction<fn_type, db_transaction_result_t<fn_type>>(*this, std::move(fn), std::move(options)));
    }

    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, db_transaction_options tx_options, operation_options options) const {
        return with_options(std::move(options)).in_transaction(std::move(fn), std::move(tx_options));
    }

    template <db_transaction_callback fn_type>
    [[nodiscard]] task<db_transaction_result_t<fn_type>> in_transaction(fn_type fn, operation_options options) const {
        return with_options(std::move(options)).in_transaction(std::move(fn), db_transaction_options{});
    }

private:
    static void validate_transaction_options(const db_transaction_options& tx_options) {
        if (tx_options.retry_base_delay_.value() <= timeout_duration::duration_type::zero() ||
            tx_options.retry_max_delay_.value() < tx_options.retry_base_delay_.value()) {
            throw std::invalid_argument("database transaction retry backoff delays must be positive and non-decreasing");
        }
    }
    [[nodiscard]] task<db_stream_result> query_stream_owned(std::string_view sql, db_statement_policy policy, std::span<db_value> params) const;
    [[nodiscard]] task<db_transaction> begin_transaction(db_transaction_options options = {}) const;

    template <typename fn_type, typename result_type>
    static task<result_type> run_in_transaction(db_executor executor, fn_type fn, db_transaction_options tx_options) {
        const auto driver = executor.query_driver();
        const auto base_ticks = static_cast<std::uint64_t>(tx_options.retry_base_delay_.value().count());
        const auto max_ticks = static_cast<std::uint64_t>(tx_options.retry_max_delay_.value().count());
        std::optional<operation_deadline> overall_deadline;
        if (executor.options_.timeout_) {
            overall_deadline.emplace(executor.options_.timeout_->deadline_from(std::chrono::steady_clock::now()));
        }

        for (std::uint32_t attempt = 0;; ++attempt) {
            if (executor.options_.stop_token_.stop_requested() || executor.request_stop_.stop_requested()) {
                throw db_error(backend_error_code::cancelled, driver, "database transaction cancelled");
            }
            if (overall_deadline && overall_deadline->expired()) {
                throw db_error(backend_error_code::timeout, driver, "database transaction timed out");
            }

            auto attempt_executor = executor;
            if (overall_deadline) {
                attempt_executor.options_.timeout_ = overall_deadline->timeout();
            }

            auto tx = co_await attempt_executor.begin_transaction(tx_options);
            std::exception_ptr failure;
            bool retryable_failure = false;
            if constexpr (std::is_void_v<result_type>) {
                try {
                    co_await std::invoke(fn, tx);
                    if (tx.active()) {
                        co_await tx.commit_in_scope();
                    }
                    co_return;
                } catch (const db_error& error) {
                    retryable_failure = is_retryable_db_error(error);
                    failure = std::current_exception();
                } catch (...) {
                    failure = std::current_exception();
                }
            } else {
                std::optional<result_type> result;
                try {
                    result.emplace(co_await std::invoke(fn, tx));
                    if (tx.active()) {
                        co_await tx.commit_in_scope();
                    }
                    co_return std::move(*result);
                } catch (const db_error& error) {
                    retryable_failure = is_retryable_db_error(error);
                    failure = std::current_exception();
                } catch (...) {
                    failure = std::current_exception();
                }
            }

            if (tx.active()) {
                try {
                    co_await tx.rollback_in_scope();
                } catch (...) {
                    if (tx.active()) {
                        tx.reset();
                    }
                }
            }

            if (!retryable_failure || attempt >= tx_options.max_retries_) {
                std::rethrow_exception(failure);
            }

            std::uint64_t cap_ticks = max_ticks;
            if (attempt < 62U) {
                const std::uint64_t factor = std::uint64_t{1} << attempt;
                if (base_ticks <= max_ticks / factor) {
                    cap_ticks = (std::min)(max_ticks, base_ticks * factor);
                }
            }
            if (cap_ticks > 0) {
                auto seed = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count()) ^
                    (static_cast<std::uint64_t>(attempt) * 0x9e3779b97f4a7c15ULL) ^
                    reinterpret_cast<std::uintptr_t>(&executor);
                seed += 0x9e3779b97f4a7c15ULL;
                seed = (seed ^ (seed >> 30)) * 0xbf58476d1ce4e5b9ULL;
                seed = (seed ^ (seed >> 27)) * 0x94d049bb133111ebULL;
                seed ^= (seed >> 31);
                const auto jitter = timeout_duration::duration_type(static_cast<timeout_duration::duration_type::rep>(seed % (cap_ticks + 1ULL)));
                if (jitter > timeout_duration::duration_type::zero()) {
                    if (overall_deadline) {
                        const auto remaining = overall_deadline->remaining();
                        if (!remaining || *remaining <= jitter) {
                            throw db_error(backend_error_code::timeout, driver, "database transaction timed out");
                        }
                    }
                    linked_operation_options linked(executor.options_, executor.request_stop_);
                    const auto sleep_res = co_await sleep_for(executor.worker(), jitter, linked.options().stop_token_);
                    if (sleep_res != sleep_status::elapsed) {
                        throw db_error(backend_error_code::cancelled, driver, "database transaction retry cancelled");
                    }
                }
            }
        }
    }
    friend struct detail::db_executor_access;
    friend class detail::db_registry;
    friend class db_command_set<db_executor>;
    friend class db_pipeline;
    friend class db_statement_runner;
    friend class pg_executor;

    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] task<db_rows> start_query(std::string sql, std::vector<db_value> params, db_statement_policy policy) const;
    [[nodiscard]] task<db_exec_result> start_execute(std::string sql, std::vector<db_value> params, db_statement_policy policy) const;
    [[nodiscard]] task<db_rows> query_task(const db_query& query, std::optional<db_statement_policy> policy = std::nullopt) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count) const;

    // cache is nullptr when the alias has no query cache; without Redis
    // support it is always nullptr. `io_metrics` is the request's counter
    // block, or null outside a request.
    db_executor(detail::db_pool_ref_type client, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, db_statement_policy statement_policy = db_statement_policy::cached) noexcept;
    [[nodiscard]] detail::db_query_backend query_backend() const;
    static task<db_stream_result> query_stream_prepared(detail::db_pool_ref_type client, std::string sql, std::vector<db_value> params, db_statement_policy policy, ::ruvia::capability_scope& capability_scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    static task<db_transaction> begin_transaction_prepared(detail::db_query_backend backend, ::ruvia::capability_scope& capability_scope, operation_options operation_options, stop_token request_stop, db_transaction_options transaction_options, db_statement_policy statement_policy);

    detail::db_query_cache_state* cache_{nullptr};
    detail::db_pool_ref_type client_;
    request_io_metrics* io_metrics_{nullptr};
    operation_options options_;
    db_statement_policy statement_policy_{db_statement_policy::cached};
    // The caller request's cancellation, linked into every operation; empty
    // outside a request.
    stop_token request_stop_;
    friend db_executor detail::db_from_services(ruvia::const_worker_services);
    friend db_executor detail::db_from_services(ruvia::const_worker_services, std::string_view);
    [[nodiscard]] db_executor bind_caller_scope(::ruvia::capability_scope& scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) &&;
    void expire_capability() noexcept;
    ::ruvia::capability_registration<&db_executor::expire_capability> registration_;
};

class db_pipeline_result final {
public:
    explicit db_pipeline_result(db_rows rows) noexcept :
        value_(std::move(rows)) {}
    explicit db_pipeline_result(db_exec_result exec) noexcept :
        value_(exec) {}

    [[nodiscard]] bool has_rows() const noexcept {
        return std::holds_alternative<db_rows>(value_);
    }

    [[nodiscard]] bool is_exec() const noexcept {
        return std::holds_alternative<db_exec_result>(value_);
    }

    [[nodiscard]] const db_rows& rows() const& RUVIA_LIFETIMEBOUND {
        return std::get<db_rows>(value_);
    }
    const db_rows& rows() const&& = delete;

    [[nodiscard]] db_rows take_rows() && {
        return std::get<db_rows>(std::move(value_));
    }

    [[nodiscard]] const db_exec_result& exec() const& RUVIA_LIFETIMEBOUND {
        return std::get<db_exec_result>(value_);
    }
    const db_exec_result& exec() const&& = delete;

private:
    std::variant<db_rows, db_exec_result> value_;
};

class db_pipeline final {
public:
    db_pipeline(const db_pipeline&) = delete;
    db_pipeline& operator=(const db_pipeline&) = delete;
    db_pipeline(db_pipeline&& other) noexcept;
    db_pipeline& operator=(db_pipeline&&) = delete;
    ~db_pipeline();

    [[nodiscard]] std::size_t size() const noexcept {
        return commands_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return commands_.empty();
    }
    void clear() noexcept {
        commands_.clear();
    }

    db_pipeline& query(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {
        return add_command(sql, params, true, statement_policy_);
    }
    [[nodiscard]] db_pipeline&& query(std::string_view sql, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(query(sql, params));
    }
    db_pipeline& query(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {
        return add_command(sql, params, true, policy);
    }
    [[nodiscard]] db_pipeline&& query(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(query(sql, policy, params));
    }
    db_pipeline& query(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    db_pipeline&& query(std::string_view sql, std::initializer_list<db_value> params) && = delete;
    db_pipeline& query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;
    db_pipeline&& query(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) && = delete;
    db_pipeline& query(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] db_pipeline&& query(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) && RUVIA_LIFETIMEBOUND {
        return std::move(query(q, policy));
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    db_pipeline& query(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return add_command_owned(sql, std::span<db_value>(values), true, statement_policy_);
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] db_pipeline&& query(std::string_view sql, params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(query(sql, std::forward<params_type>(params)...));
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    db_pipeline& query(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return add_command_owned(sql, std::span<db_value>(values), true, policy);
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] db_pipeline&& query(std::string_view sql, db_statement_policy policy, params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(query(sql, policy, std::forward<params_type>(params)...));
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    db_pipeline& query(params_type&&... params) & RUVIA_LIFETIMEBOUND {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(driver_);
        return query(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] db_pipeline&& query(params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(query<sql, driver>(std::forward<params_type>(params)...));
    }

    db_pipeline& execute(std::string_view sql, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {
        return add_command(sql, params, false, statement_policy_);
    }
    [[nodiscard]] db_pipeline&& execute(std::string_view sql, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(sql, params));
    }
    db_pipeline& execute(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) & RUVIA_LIFETIMEBOUND {
        return add_command(sql, params, false, policy);
    }
    [[nodiscard]] db_pipeline&& execute(std::string_view sql, db_statement_policy policy, std::span<const db_value> params = {}) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(sql, policy, params));
    }
    db_pipeline& execute(std::string_view sql, std::initializer_list<db_value> params) & = delete;
    db_pipeline&& execute(std::string_view sql, std::initializer_list<db_value> params) && = delete;
    db_pipeline& execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) & = delete;
    db_pipeline&& execute(std::string_view sql, db_statement_policy policy, std::initializer_list<db_value> params) && = delete;
    db_pipeline& execute(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) & RUVIA_LIFETIMEBOUND;
    [[nodiscard]] db_pipeline&& execute(const db_query& q, std::optional<db_statement_policy> policy = std::nullopt) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(q, policy));
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    db_pipeline& execute(std::string_view sql, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return add_command_owned(sql, std::span<db_value>(values), false, statement_policy_);
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] db_pipeline&& execute(std::string_view sql, params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(sql, std::forward<params_type>(params)...));
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    db_pipeline& execute(std::string_view sql, db_statement_policy policy, params_type&&... params) & RUVIA_LIFETIMEBOUND {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return add_command_owned(sql, std::span<db_value>(values), false, policy);
    }
    template <typename... params_type>
        requires db_parameter_pack<params_type...>
    [[nodiscard]] db_pipeline&& execute(std::string_view sql, db_statement_policy policy, params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(execute(sql, policy, std::forward<params_type>(params)...));
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    db_pipeline& execute(params_type&&... params) & RUVIA_LIFETIMEBOUND {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(driver_);
        return execute(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(db_parameter<params_type> && ...)
    [[nodiscard]] db_pipeline&& execute(params_type&&... params) && RUVIA_LIFETIMEBOUND {
        return std::move(execute<sql, driver>(std::forward<params_type>(params)...));
    }

    [[nodiscard]] task<std::vector<db_pipeline_result>> flush(operation_options options = {}) &;
    [[nodiscard]] task<std::vector<db_pipeline_result>> flush(operation_options options = {}) &&;

private:
    friend class db_executor;
    friend class db_transaction;
    friend class db_transaction_operations;

    db_pipeline(detail::db_pool_ref_type client, ::ruvia::capability_scope& scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache, operation_options options, stop_token request_stop, db_driver driver, db_statement_policy statement_policy) noexcept;
    db_pipeline(db_transaction& transaction, operation_options options, db_statement_policy statement_policy) noexcept;

    db_pipeline& add_command(std::string_view sql, std::span<const db_value> params, bool returns_rows, db_statement_policy policy);
    db_pipeline& add_command_owned(std::string_view sql, std::span<db_value> params, bool returns_rows, db_statement_policy policy);
    void expire_capability() noexcept;
    static task<std::vector<db_pipeline_result>> flush_pooled_task(detail::db_pool_ref_type client, detail::db_query_cache_state* cache, request_io_metrics* io_metrics, operation_options options, stop_token request_stop, std::vector<detail::db_pipeline_command> commands);

    std::vector<detail::db_pipeline_command> commands_{};
    std::variant<detail::db_pool_ref_type, std::weak_ptr<db_transaction::state_type>> target_{};
    detail::db_query_cache_state* cache_{nullptr};
    request_io_metrics* io_metrics_{nullptr};
    operation_options options_{};
    stop_token request_stop_{};
    db_driver driver_{db_driver::unspecified};
    db_statement_policy statement_policy_{db_statement_policy::cached};
    ::ruvia::capability_registration<&db_pipeline::expire_capability> registration_{};
};

// Lightweight non-templated statement execution handle shared by ORM
// repositories and query builders across pooled executors, transactions and
// transaction option views.
class db_statement_runner final {
public:
    explicit db_statement_runner(const db_executor& executor) noexcept;
    explicit db_statement_runner(db_transaction& transaction RUVIA_LIFETIMEBOUND) noexcept;
    db_statement_runner(db_transaction&&) = delete;
    db_statement_runner(const db_transaction&&) = delete;
    explicit db_statement_runner(const db_transaction_operations& transaction) noexcept;
    db_statement_runner(const db_statement_runner&) noexcept = default;
    db_statement_runner& operator=(const db_statement_runner&) = delete;
    db_statement_runner(db_statement_runner&&) noexcept = default;
    db_statement_runner& operator=(db_statement_runner&&) = delete;
    ~db_statement_runner() = default;

    [[nodiscard]] db_driver query_driver() const;
    void require_active() const;
    [[nodiscard]] task<db_rows> query(const db_query& query) const;
    [[nodiscard]] task<db_exec_result> execute(const db_query& query) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const;

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> query_mapped(const db_query& query, mapper_type mapper) const {
        auto prepared = start_query_task(query);
        auto mapped = detail::map_db_query<result_type>(std::move(prepared), std::move(mapper));
        return capability_scope().attach(std::move(mapped));
    }

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<std::pair<result_type, std::uint64_t>> query_mapped_and_count(const db_query& query, const db_query& count, mapper_type mapper) const {
        auto prepared = start_query_and_count_task(query, count);
        auto mapped = detail::map_db_query_and_count<result_type>(std::move(prepared), std::move(mapper));
        return capability_scope().attach(std::move(mapped));
    }

private:
    template <typename>
    friend class db_repository;
    template <typename>
    friend class db_query_builder;
    template <typename>
    friend class db_write_query_builder;

    [[nodiscard]] task<db_exec_result> execute_prepared(std::string sql) const;
    void require_streamable() const;
    [[nodiscard]] task<db_stream_result> query_stream_prepared(std::string sql, std::vector<db_value> params) const;
    [[nodiscard]] task<db_rows> start_query_task(const db_query& query) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> start_query_and_count_task(const db_query& query, const db_query& count) const;
    [[nodiscard]] ::ruvia::capability_scope& capability_scope() const;

    std::variant<db_executor, db_transaction*, db_transaction_operations> target_;
};

// One database pool bound to one Ruvia event loop. It is the standalone
// counterpart of worker_services_access::db(): application-created and attached workers use
// the same worker-local backend without an HTTP application or a special context.
class db_client final {
public:
    db_client(event_loop_ref loop, const db_config& config);
    // Cache operations delegate to a caller-supplied db_query_cache_store on
    // the same worker. Shut this client down before retiring the store's dependencies.
    db_client(event_loop_ref loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy);
#ifdef RUVIA_ENABLE_REDIS
    // Cache operations borrow an existing Redis capability on the same worker.
    // Connect Redis first and shut this client down before its Redis owner.
    db_client(event_loop_ref loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy);
#endif
    ~db_client();

    db_client(const db_client&) = delete;
    db_client& operator=(const db_client&) = delete;
    db_client(db_client&&) = delete;
    db_client& operator=(db_client&&) = delete;

    // Lazy and worker-affine. Options are owned at call time; the timeout
    // starts with the task and covers DNS, connection and initialization.
    // It may only tighten configuration. Only the first starter may connect.
    [[nodiscard]] task<void> connect(operation_options options = {}) &;
    task<void> connect(operation_options = {}) && = delete;

    // Handles and operations borrow this client's open lifecycle. A temporary
    // client would begin pool shutdown at the end of the full expression.
    // Each call registers one allocation-free capability with the client
    // operation scope, so keep the returned handle for a sequence of commands
    // instead of calling executor() per command. Like db(host), the handle
    // carries no operation options; derive them with with_options().
    [[nodiscard]] db_executor executor() const& RUVIA_LIFETIMEBOUND;
    db_executor executor() const&& = delete;

    // Idempotent and callable from any thread. Pool teardown runs on the bound
    // event loop; use shutdown() when its completion must be awaited.
    void request_stop() noexcept;
    // Pending pool waiters report backend_error_code::closing, distinct from
    // user-token cancellation (backend_error_code::cancelled).
    // Requests cancellation, joins worker-owned operations, and completes on
    // the bound event loop after the client teardown is finished.
    [[nodiscard]] task<void> shutdown() &;
    task<void> shutdown() && = delete;

    [[nodiscard]] const worker_ref& worker() const& noexcept RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;

private:
    friend struct detail::db_executor_access;
    std::shared_ptr<detail::db_client_state> state_;
};

// Immediate host installer for `host.install(use_db(...))` or
// `host.install(clear_db())` to clear all registered database aliases before start.
class db_installer final {
public:
    void operator()(application& app) &&;
    void operator()(test_app& app) &&;
    void operator()(application&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;

private:
    friend db_installer use_db(db_registration_config config) noexcept;
    friend db_installer use_db(db_config config) noexcept;
    friend db_installer clear_db() noexcept;

    explicit db_installer(std::optional<db_registration_config> config) noexcept :
        config_(std::move(config)) {}

    std::optional<db_registration_config> config_;
};

// Immediate host installer for `host.install(bind_db(alias, client))`.
class borrowed_db_installer final {
public:
    void operator()(::ruvia::router& target) &&;
    void operator()(test_app& target) &&;
    void operator()(::ruvia::router&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;

private:
    friend borrowed_db_installer bind_db(borrowed_text alias, const db_client& client) noexcept;

    borrowed_db_installer(borrowed_text alias, const db_client& client) noexcept :
        alias_(alias),
        client_(&client) {}

    borrowed_text alias_;
    const db_client* client_;
};

[[nodiscard]] inline db_installer use_db(db_registration_config config) noexcept {
    return db_installer(std::move(config));
}
[[nodiscard]] inline db_installer use_db(db_config config) noexcept {
    return db_installer(db_registration_config{.config_ = std::move(config)});
}
[[nodiscard]] inline db_installer clear_db() noexcept {
    return db_installer(std::nullopt);
}
[[nodiscard]] inline borrowed_db_installer bind_db(borrowed_text alias, const db_client& client RUVIA_LIFETIMEBOUND) noexcept {
    return borrowed_db_installer(alias, client);
}
borrowed_db_installer bind_db(borrowed_text, const db_client&&) = delete;

// Resolves a worker-local database executor from context, request_stream, or
// web_worker_context.
template <typename host_type>
[[nodiscard]] db_executor db(const worker_services_access<host_type>& host) {
    return detail::db_from_services(host.worker_services());
}
template <typename host_type>
[[nodiscard]] db_executor db(const worker_services_access<host_type>& host, std::string_view alias) {
    return detail::db_from_services(host.worker_services(), alias);
}
template <typename host_type>
db_executor db(const worker_services_access<host_type>&&) = delete;
template <typename host_type>
db_executor db(const worker_services_access<host_type>&&, std::string_view) = delete;

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
