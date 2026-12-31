#pragma once

#ifdef RUVIA_ENABLE_DATABASE

#include <array>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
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
#include "ruvia/db_config.h"
#include "ruvia/decimal_text.h"
#include "ruvia/entity_storage.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_scalars.h"

namespace ruvia {

class db_value;

namespace detail {

template <typename container_type, typename item_type>
class db_indexed_iterator;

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
            case backend_error_code::io_error:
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

template <typename t_type, bool allow_array>
    requires is_ruvia_array<t_type>
struct db_mapped_value_traits<t_type, allow_array> : std::bool_constant<allow_array && db_mapped_value_traits<typename ruvia_array_traits<t_type>::value_type, false>::value> {};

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
    [[nodiscard]] byte_view bytes() const& RUVIA_LIFETIMEBOUND;
    byte_view bytes() const&& = delete;
    [[nodiscard]] inline ruvia::model_bytes take_bytes() &&;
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
// excluded: it configures a handle or pipeline command, not a SQL value.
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
    // Shared cache hits use frame-relative offsets instead of copying arenas.
    std::shared_ptr<const std::string> shared_frame_{};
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
    template <typename, typename>
    friend class detail::db_indexed_iterator;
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

namespace detail {

template <typename container_type, typename item_type>
class db_indexed_iterator final {
public:
    using iterator_category = std::random_access_iterator_tag;
    using difference_type = std::ptrdiff_t;
    using value_type = item_type;

    db_indexed_iterator() noexcept = default;

    [[nodiscard]] value_type operator*() const noexcept {
        return make_item(index_);
    }
    [[nodiscard]] value_type operator[](difference_type offset) const noexcept {
        return make_item(static_cast<std::uint32_t>(static_cast<difference_type>(index_) + offset));
    }
    db_indexed_iterator& operator++() noexcept {
        ++index_;
        return *this;
    }
    db_indexed_iterator operator++(int) noexcept {
        auto copy = *this;
        ++index_;
        return copy;
    }
    db_indexed_iterator& operator--() noexcept {
        --index_;
        return *this;
    }
    db_indexed_iterator operator--(int) noexcept {
        auto copy = *this;
        --index_;
        return copy;
    }
    db_indexed_iterator& operator+=(difference_type n) noexcept {
        index_ = static_cast<std::uint32_t>(static_cast<difference_type>(index_) + n);
        return *this;
    }
    db_indexed_iterator& operator-=(difference_type n) noexcept {
        index_ = static_cast<std::uint32_t>(static_cast<difference_type>(index_) - n);
        return *this;
    }
    [[nodiscard]] friend db_indexed_iterator operator+(db_indexed_iterator it, difference_type n) noexcept {
        it += n;
        return it;
    }
    [[nodiscard]] friend db_indexed_iterator operator+(difference_type n, db_indexed_iterator it) noexcept {
        it += n;
        return it;
    }
    [[nodiscard]] friend db_indexed_iterator operator-(db_indexed_iterator it, difference_type n) noexcept {
        it -= n;
        return it;
    }
    [[nodiscard]] friend difference_type operator-(const db_indexed_iterator& left, const db_indexed_iterator& right) noexcept {
        return static_cast<difference_type>(left.index_) - static_cast<difference_type>(right.index_);
    }
    [[nodiscard]] friend auto operator<=>(const db_indexed_iterator& left, const db_indexed_iterator& right) noexcept {
        return left.index_ <=> right.index_;
    }
    [[nodiscard]] friend bool operator==(const db_indexed_iterator&, const db_indexed_iterator&) noexcept = default;

private:
    friend container_type;
    static constexpr bool has_row_index = std::same_as<value_type, db_field>;

    db_indexed_iterator(const db_rows_storage* storage, std::uint32_t index) noexcept
        requires(!has_row_index)
        :
        storage_(storage),
        index_(index) {}
    db_indexed_iterator(const db_rows_storage* storage, std::uint32_t row_index, std::uint32_t column_index) noexcept
        requires has_row_index
        :
        storage_(storage),
        row_index_(row_index),
        index_(column_index) {}

    [[nodiscard]] value_type make_item(std::uint32_t index) const noexcept {
        if constexpr (has_row_index) {
            return value_type(storage_, row_index_, index);
        } else {
            return value_type(storage_, index);
        }
    }

    const db_rows_storage* storage_{nullptr};
    std::uint32_t row_index_{0};
    std::uint32_t index_{0};
};

// A fallback view can outlive get_or just as a view into the row can.
// Accept stable owners and actual borrowed values, not temporary containers.
template <typename target_type, typename source_type>
concept db_row_fallback = std::constructible_from<target_type, source_type&&> &&
    ((!std::same_as<std::remove_cv_t<target_type>, std::string_view> && !std::same_as<std::remove_cv_t<target_type>, byte_view>) ||
        std::is_lvalue_reference_v<source_type> || std::ranges::borrowed_range<source_type> ||
        std::is_pointer_v<source_type> || std::same_as<std::remove_cv_t<source_type>, borrowed_text> || std::same_as<std::remove_cv_t<source_type>, borrowed_bytes>);

}  // namespace detail

class db_row final {
public:
    using const_iterator = detail::db_indexed_iterator<db_row, db_field>;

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
    // Returns std::nullopt when out of range or NULL; throws conversion_error on type mismatch.
    template <typename t_type>
    [[nodiscard]] std::optional<t_type> try_get(std::size_t index) const {
        if (index >= size()) {
            return std::nullopt;
        }
        return (*this)[index].template as<t_type>();
    }
    // Returns std::nullopt when absent or NULL; throws std::invalid_argument on duplicate column or conversion_error on type mismatch.
    template <typename t_type>
    [[nodiscard]] std::optional<t_type> try_get(std::string_view column) const {
        const auto lookup = find(column);
        if (lookup.status_ == unique_lookup_status::absent) {
            return std::nullopt;
        }
        if (lookup.status_ == unique_lookup_status::repeated) {
            throw std::invalid_argument("database result column name is ambiguous");
        }
        return lookup.value_.template as<t_type>();
    }
    template <typename t_type, typename fallback_type>
        requires detail::db_row_fallback<t_type, fallback_type>
    [[nodiscard]] t_type get_or(std::size_t index, fallback_type&& fallback) const {
        if (auto value = try_get<t_type>(index)) {
            return std::move(*value);
        }
        return t_type(std::forward<fallback_type>(fallback));
    }
    template <typename t_type, typename fallback_type>
        requires detail::db_row_fallback<t_type, fallback_type>
    [[nodiscard]] t_type get_or(std::string_view column, fallback_type&& fallback) const {
        if (auto value = try_get<t_type>(column)) {
            return std::move(*value);
        }
        return t_type(std::forward<fallback_type>(fallback));
    }
    [[nodiscard]] std::span<const std::string> column_names() const noexcept;
    [[nodiscard]] const_iterator begin() const noexcept {
        return const_iterator(storage_, row_index_, 0);
    }
    [[nodiscard]] const_iterator end() const noexcept {
        return const_iterator(storage_, row_index_, static_cast<std::uint32_t>(size()));
    }

private:
    friend struct detail::db_result_access;
    template <typename, typename>
    friend class detail::db_indexed_iterator;
    friend class db_rows;
    friend class db_stream_result;

    db_row(const detail::db_rows_storage* storage, std::uint32_t row_index) noexcept :
        storage_(storage),
        row_index_(row_index) {}

    const detail::db_rows_storage* storage_{nullptr};
    std::uint32_t row_index_{0};
};
static_assert(sizeof(db_row) <= 16);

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

template <typename projection_type>
class db_projection_view;

namespace detail {

template <typename projection_type, typename callback_type>
concept db_borrowed_visit = requires(callback_type& visit, const db_projection_view<projection_type>& row) {
    typename db_projection_view<projection_type>::columns_type;
    { visit(row) } -> std::same_as<void>;
};

}  // namespace detail

class db_rows final {
public:
    using const_iterator = detail::db_indexed_iterator<db_rows, db_row>;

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

    // Defined in db_entity_codec.h. Keep this result alive and unmoved for
    // the entire traversal. The projection itself lives only during visit.
    template <typename projection_type, typename callback_type>
        requires detail::db_borrowed_visit<projection_type, callback_type>
    void for_each_borrowed(callback_type&& visit) const&;
    template <typename projection_type, typename callback_type>
    void for_each_borrowed(callback_type&&) const&& = delete;

private:
    friend struct detail::db_result_access;

    db_rows() noexcept;

    detail::db_rows_storage storage_;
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
        result_value.storage_.shared_frame_.reset();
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

[[nodiscard]] std::uint64_t db_count_value(const db_rows& rows);

}  // namespace detail

}  // namespace ruvia

#endif  // RUVIA_ENABLE_DATABASE
