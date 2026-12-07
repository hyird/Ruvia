#pragma once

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

#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/client_transport_config.h"
#include "ruvia/db_config.h"
#include "ruvia/db_query_cache_store.h"
#include "ruvia/decimal_text.h"
#include "ruvia/entity_storage.h"
#include "ruvia/event_loop.h"
#include "ruvia/fixed_string.h"
#include "ruvia/ip_address.h"
#include "ruvia/lifetimebound.h"
#include "ruvia/model_value.h"
#include "ruvia/operation_options.h"
#include "ruvia/operation_scope.h"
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

namespace detail {

struct mariadb_driver;
struct postgresql_driver;
template <typename driver_type>
class db_pool;

// Closed, allocation-free reference to one concrete database pool. Database
// operations cross exactly one explicit branch; there is no virtual dispatch,
// shared ownership, or request-path allocation.
using db_pool_ref_type = std::variant<std::monostate, db_pool<mariadb_driver>*, db_pool<postgresql_driver>*>;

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

class db_error final : public std::system_error {
private:
    struct detail_payload final {
        std::string sql_state_;
        std::string constraint_name_;
    };

public:
    db_error(backend_error_code code, std::optional<db_driver> driver, std::string_view message, std::optional<std::int64_t> native_code = std::nullopt, std::string_view sql_state = {}, std::string_view constraint_name = {}) :
        std::system_error(make_error_code(code), std::string(message)),
        driver_(driver),
        native_code_(native_code),
        details_(!sql_state.empty() || !constraint_name.empty() ? std::make_shared<const detail_payload>(detail_payload{std::string(sql_state), std::string(constraint_name)}) : nullptr) {}

    db_error(const db_error&) noexcept = default;
    db_error(db_error&&) noexcept = default;
    db_error& operator=(const db_error&) noexcept = default;
    db_error& operator=(db_error&&) noexcept = default;

    [[nodiscard]] std::optional<db_driver> driver() const noexcept {
        return driver_;
    }

    [[nodiscard]] std::optional<std::int64_t> native_code() const noexcept {
        return native_code_;
    }

    [[nodiscard]] std::optional<std::string_view> sql_state() const& noexcept RUVIA_LIFETIMEBOUND {
        if (details_ == nullptr || details_->sql_state_.empty()) {
            return std::nullopt;
        }
        return details_->sql_state_;
    }

    [[nodiscard]] std::optional<std::string_view> sql_state() const&& = delete;

    [[nodiscard]] std::optional<std::string_view> constraint_name() const& noexcept RUVIA_LIFETIMEBOUND {
        if (details_ == nullptr || details_->constraint_name_.empty()) {
            return std::nullopt;
        }
        return details_->constraint_name_;
    }

    [[nodiscard]] std::optional<std::string_view> constraint_name() const&& = delete;

private:
    std::optional<db_driver> driver_;
    std::optional<std::int64_t> native_code_;
    std::shared_ptr<const detail_payload> details_;
};

// Server-side transaction conflicts only; connection errors and client timeouts are not retryable.
[[nodiscard]] bool is_retryable_db_error(const db_error& error) noexcept;

// On the given worker, invoke fn() once per attempt to create a fresh task.
// Each invocation must own the whole transaction (including commit/rollback)
// and must not perform side effects that cannot safely be repeated.
template <typename fn_type, typename result_type = typename std::invoke_result_t<fn_type&>::value_type>
    requires std::same_as<std::invoke_result_t<fn_type&>, task<result_type>>
[[nodiscard]] task<result_type> retry_deadlock(worker_ref worker, stop_token stop, fn_type fn, int max_attempts = 4) {
    if (max_attempts <= 0) {
        throw std::invalid_argument("database retry max_attempts must be positive");
    }
    if (!worker.is_current()) {
        throw std::logic_error("database retry requires its owning worker");
    }

    auto delay = std::chrono::milliseconds(15);
    constexpr auto max_delay = std::chrono::milliseconds(15 * 1024);
    for (int attempt = 1; !stop.stop_requested(); ++attempt) {
        try {
            if constexpr (std::is_void_v<result_type>) {
                co_await std::invoke(fn);
                co_return;
            } else {
                co_return co_await std::invoke(fn);
            }
        } catch (const db_error& error) {
            if (attempt == max_attempts || !is_retryable_db_error(error)) {
                throw;
            }
        }
        if (co_await sleep_for(worker, delay, stop) == sleep_status::stop_requested) {
            break;
        }
        if (delay < max_delay) {
            delay *= 2;
        }
    }
    throw db_error(backend_error_code::cancelled, std::nullopt, "database retry cancelled");
}

namespace detail {

class db_registry;
class db_migration_runner;
struct db_value_access;
struct db_result_access;

}  // namespace detail

enum class db_value_type : std::uint8_t { null,
    string,
    signed_value,
    unsigned_value,
    double_,
    bool_,
    bytes };

namespace detail {

template <typename t_type, bool allow_array = true>
struct db_mapped_value_traits : std::bool_constant<text_scalar<t_type> && !std::is_same_v<t_type, std::string_view>> {};

template <typename t_type, bool allow_array>
struct db_mapped_value_traits<std::optional<t_type>, allow_array> : db_mapped_value_traits<t_type, allow_array> {};

template <typename t_type, bool allow_array>
struct db_mapped_value_traits<std::vector<t_type>, allow_array> : std::bool_constant<allow_array && db_mapped_value_traits<t_type, false>::value> {};

}  // namespace detail

// Mapped SQL values own their text/bytes independently of db_rows: numbers, bool,
// std::string, ruvia::string, ruvia::bytes, uuid, decimal, dates/timestamps,
// RUVIA_ENUM, and one-dimensional std::vector values.
// Optional wrappers preserve ownership, including nullable array elements;
// borrowed views, references, and nested arrays are not mapped value types.
template <typename t_type>
concept db_mapped_value = detail::db_mapped_value_traits<t_type>::value;

class db_value final {
private:
    struct utc_timestamp_text final {
        std::string value_;
    };

    using storage_type = std::variant<std::monostate, borrowed_text, std::string, std::int64_t, std::uint64_t, double, bool, borrowed_bytes, ruvia::bytes, utc_timestamp_text>;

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
    db_value(const ruvia::bytes& value) noexcept;
    db_value(ruvia::bytes&&) = delete;
    db_value(const ruvia::bytes&&) = delete;

    template <typename allocator_type>
    db_value(const std::vector<std::byte, allocator_type>& value) noexcept :
        db_value(byte_view(value)) {}
    template <typename allocator_type>
    db_value(std::vector<std::byte, allocator_type>&&) = delete;
    template <typename allocator_type>
    db_value(const std::vector<std::byte, allocator_type>&&) = delete;

    db_value(bool value) noexcept;
    db_value(const uuid& value);
    db_value(const decimal& value);
    db_value(civil_date value);
    db_value(utc_seconds value);
    db_value(utc_milliseconds value);
    db_value(utc_microseconds value);

    template <typename enum_type>
        requires detail::is_ruvia_enum<std::remove_cvref_t<enum_type>>
    db_value(enum_type value) :
        db_value(detail::require_enum_name(value)) {}

    db_value(const db_value& other);
    db_value(db_value&&) noexcept = default;
    db_value& operator=(const db_value&) = delete;
    db_value& operator=(db_value&&) = delete;

    template <typename t_type>
        requires detail::is_model_integer<std::remove_cvref_t<t_type>>
    db_value(t_type value) noexcept :
        storage_(make_integer_storage(value)) {}

    // 有限输入超出 double 范围时在构造阶段抛出 std::out_of_range，
    // 不先窄化成无穷大。普通精度舍入及显式非有限输入的后续校验保持不变。
    template <typename t_type>
        requires std::is_floating_point_v<std::remove_cvref_t<t_type>>
    db_value(t_type value) :
        storage_(std::in_place_type<double>, detail::checked_model_float<double>(value)) {}

    // Reading a different alternative throws std::bad_variant_access; values
    // are never coerced. Text and bytes borrow this value and, for borrowed inputs,
    // the original source. Compiled statements own their parameter text and bytes.
    [[nodiscard]] db_value_type type() const noexcept;
    [[nodiscard]] std::string_view text() const& RUVIA_LIFETIMEBOUND;
    std::string_view text() const&& = delete;
    [[nodiscard]] inline std::string take_text() &&;
    std::string take_text() & = delete;
    [[nodiscard]] byte_view bytes() const& RUVIA_LIFETIMEBOUND;
    byte_view bytes() const&& = delete;
    [[nodiscard]] inline ruvia::bytes take_bytes() &&;
    ruvia::bytes take_bytes() & = delete;
    [[nodiscard]] std::int64_t signed_value() const;
    [[nodiscard]] std::uint64_t unsigned_value() const;
    [[nodiscard]] double double_value() const;
    [[nodiscard]] bool bool_value() const;

private:
    friend struct detail::db_value_access;

    // Tagged so they never compete with the public borrowing constructors: an
    // owning lvalue argument still borrows through string_view / byte_view.
    db_value(std::in_place_type_t<std::string>, std::string value) noexcept;
    db_value(std::in_place_type_t<ruvia::bytes>, ruvia::bytes value) noexcept;

    template <typename t_type>
    [[nodiscard]] static storage_type make_integer_storage(t_type value) noexcept {
        if constexpr (std::is_signed_v<std::remove_cvref_t<t_type>>) {
            return storage_type(std::in_place_type<std::int64_t>, static_cast<std::int64_t>(value));
        } else {
            return storage_type(std::in_place_type<std::uint64_t>, static_cast<std::uint64_t>(value));
        }
    }

    storage_type storage_;
};

namespace detail {

struct db_value_access final {
    [[nodiscard]] static db_value owned_string(std::string value) {
        return db_value(std::in_place_type<std::string>, std::move(value));
    }

    [[nodiscard]] static db_value owned_bytes(ruvia::bytes value) {
        return db_value(std::in_place_type<ruvia::bytes>, std::move(value));
    }

    [[nodiscard]] static db_value own(db_value&& value) {
        if (const auto* borrowed = std::get_if<borrowed_text>(&value.storage_)) {
            return owned_string(std::string(borrowed->view()));
        }
        if (const auto* borrowed = std::get_if<borrowed_bytes>(&value.storage_)) {
            return owned_bytes(ruvia::bytes(borrowed->view()));
        }
        return std::move(value);
    }

    [[nodiscard]] static std::string take_text(db_value&& value) {
        auto* owned = std::get_if<std::string>(&value.storage_);
        if (auto* timestamp = std::get_if<db_value::utc_timestamp_text>(&value.storage_)) {
            owned = &timestamp->value_;
        }
        if (owned != nullptr) {
            auto result_value = std::move(*owned);
            value.storage_.template emplace<std::monostate>();
            return result_value;
        }
        return std::string(std::get<borrowed_text>(value.storage_).view());
    }

    [[nodiscard]] static ruvia::bytes take_bytes(db_value&& value) {
        if (auto* owned = std::get_if<ruvia::bytes>(&value.storage_)) {
            auto result_value = std::move(*owned);
            value.storage_.template emplace<std::monostate>();
            return result_value;
        }
        return ruvia::bytes(std::get<borrowed_bytes>(value.storage_).view());
    }

    [[nodiscard]] static bool is_utc_timestamp(const db_value& value) noexcept {
        return std::holds_alternative<db_value::utc_timestamp_text>(value.storage_);
    }

    [[nodiscard]] static std::string_view mariadb_text(const db_value& value) {
        if (const auto* timestamp = std::get_if<db_value::utc_timestamp_text>(&value.storage_)) {
            // MariaDB accepts the ISO date/time separator but rejects the UTC
            // suffix in DATETIME input. Only strip it from typed timestamps.
            return std::string_view(timestamp->value_).substr(0, timestamp->value_.size() - 1);
        }
        return value.text();
    }

    // Prepared statement parameters own their text and bytes. Requiring those
    // alternatives gives native protocols a checked borrowing boundary.
    [[nodiscard]] static const std::string& owned_text(const db_value& value) {
        if (const auto* timestamp = std::get_if<db_value::utc_timestamp_text>(&value.storage_)) {
            return timestamp->value_;
        }
        return std::get<std::string>(value.storage_);
    }
    static const std::string& owned_text(const db_value&&) = delete;

    [[nodiscard]] static byte_view owned_byte_span(const db_value& value) {
        return std::get<ruvia::bytes>(value.storage_).view();
    }
    static byte_view owned_byte_span(const db_value&&) = delete;
};

template <typename t_type>
inline constexpr bool db_owning_char_string = false;

template <typename traits_type, typename allocator_type>
inline constexpr bool db_owning_char_string<std::basic_string<char, traits_type, allocator_type>> = true;

template <>
inline constexpr bool db_owning_char_string<string> = true;

template <typename t_type>
inline constexpr bool db_owning_byte_buffer = false;

template <>
inline constexpr bool db_owning_byte_buffer<ruvia::bytes> = true;

template <typename allocator_type>
inline constexpr bool db_owning_byte_buffer<std::vector<std::byte, allocator_type>> = true;

// One value the variadic query()/execute() overloads accept. A type that
// already denotes a whole parameter sequence -- std::span, std::array, or a
// vector of db_value -- cannot construct a db_value, so it fails this concept and
// the span overload keeps winning without needing an explicit exclusion.
template <typename param_type>
concept db_parameter = std::constructible_from<db_value, param_type&&> || db_owning_char_string<std::remove_cvref_t<param_type>> || db_owning_byte_buffer<std::remove_cvref_t<param_type>>;

template <typename... params_type>
concept db_parameter_pack = sizeof...(params_type) > 0 && (db_parameter<params_type> && ...);

// DB entry points clone each value into their own storage before returning,
// moving rvalue owning string/byte parameters directly into owned storage.
template <typename param_type>
    requires db_parameter<param_type>
[[nodiscard]] db_value make_immediate_db_parameter(param_type&& param) {
    if constexpr (std::same_as<param_type&&, std::string&&>) {
        return db_value_access::owned_string(std::move(param));
    } else if constexpr (std::same_as<param_type&&, string&&>) {
        return db_value_access::owned_string(std::move(param).take_string());
    } else if constexpr (std::same_as<param_type&&, ruvia::bytes&&>) {
        return db_value_access::owned_bytes(std::move(param));
    } else if constexpr (std::same_as<param_type&&, std::vector<std::byte>&&>) {
        return db_value_access::owned_bytes(ruvia::bytes(std::move(param)));
    } else if constexpr (std::same_as<param_type&&, db_value&&>) {
        return db_value_access::own(std::move(param));
    } else if constexpr (std::same_as<std::remove_cvref_t<param_type>, db_value>) {
        if (param.type() == db_value_type::string && !db_value_access::is_utc_timestamp(param)) {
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

inline std::string db_value::take_text() && {
    return detail::db_value_access::take_text(std::move(*this));
}

inline ruvia::bytes db_value::take_bytes() && {
    return detail::db_value_access::take_bytes(std::move(*this));
}

class db_field final {
private:
    struct signed_scalar_type final {
        std::int64_t value_{0};
        std::array<char, 24> text_{};
        std::uint8_t length_{0};
    };

    struct unsigned_scalar_type final {
        std::uint64_t value_{0};
        std::array<char, 24> text_{};
        std::uint8_t length_{0};
    };

    struct double_scalar_type final {
        double value_{0.0};
        std::array<char, 32> text_{};
        std::uint8_t length_{0};
        bool single_precision_{false};
    };

    using storage_type = std::variant<
        std::monostate,
        std::string,
        borrowed_text,
        signed_scalar_type,
        unsigned_scalar_type,
        double_scalar_type,
        bool,
        ruvia::bytes>;

public:
    db_field(db_field&& other) noexcept;
    db_field& operator=(db_field&& other) noexcept;

    db_field(const db_field&) = delete;
    db_field& operator=(const db_field&) = delete;

    [[nodiscard]] db_value_type type() const noexcept;

    [[nodiscard]] std::optional<std::string_view> value() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<std::string_view> value() const&& = delete;

    [[nodiscard]] std::optional<byte_view> bytes() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::optional<byte_view> bytes() const&& = delete;

    [[nodiscard]] bool is_null() const noexcept {
        return std::holds_alternative<std::monostate>(storage_);
    }
    // string_view and byte_view are raw borrows, valid only while this field's row
    // storage remains alive. Repository mapped results instead require db_mapped_value.
    template <detail::text_scalar t_type>
        requires(!std::same_as<t_type, std::string_view>)
    [[nodiscard]] std::optional<t_type> as() const& {
        if (is_null()) {
            return std::nullopt;
        }
        if (const auto* signed_val = std::get_if<signed_scalar_type>(&storage_)) {
            if constexpr (detail::is_model_integer<t_type>) {
                if (!std::in_range<t_type>(signed_val->value_)) {
                    throw conversion_error(conversion_error::code_type::out_of_range, "text is not a valid number");
                }
                return static_cast<t_type>(signed_val->value_);
            } else if constexpr (std::is_floating_point_v<t_type>) {
                return static_cast<t_type>(signed_val->value_);
            } else if constexpr (std::is_same_v<t_type, bool>) {
                if (signed_val->value_ == 1) {
                    return true;
                }
                if (signed_val->value_ == 0) {
                    return false;
                }
                throw conversion_error(conversion_error::code_type::invalid_format, "text is not a boolean");
            }
        } else if (const auto* unsigned_val = std::get_if<unsigned_scalar_type>(&storage_)) {
            if constexpr (detail::is_model_integer<t_type>) {
                if (!std::in_range<t_type>(unsigned_val->value_)) {
                    throw conversion_error(conversion_error::code_type::out_of_range, "text is not a valid number");
                }
                return static_cast<t_type>(unsigned_val->value_);
            } else if constexpr (std::is_floating_point_v<t_type>) {
                return static_cast<t_type>(unsigned_val->value_);
            } else if constexpr (std::is_same_v<t_type, bool>) {
                if (unsigned_val->value_ == 1) {
                    return true;
                }
                if (unsigned_val->value_ == 0) {
                    return false;
                }
                throw conversion_error(conversion_error::code_type::invalid_format, "text is not a boolean");
            }
        } else if (const auto* double_val = std::get_if<double_scalar_type>(&storage_)) {
            if constexpr (std::is_floating_point_v<t_type>) {
                if (!std::isfinite(double_val->value_)) {
                    throw conversion_error(conversion_error::code_type::invalid_format, "text is not a valid number");
                }
                if constexpr (std::same_as<t_type, float>) {
                    if (double_val->value_ < std::numeric_limits<float>::lowest() || double_val->value_ > (std::numeric_limits<float>::max)()) {
                        throw conversion_error(conversion_error::code_type::out_of_range, "text is not a valid number");
                    }
                    const auto narrowed = static_cast<float>(double_val->value_);
                    if (narrowed == 0 && double_val->value_ != 0) {
                        throw conversion_error(conversion_error::code_type::out_of_range, "text is not a valid number");
                    }
                    return narrowed;
                } else {
                    return static_cast<t_type>(double_val->value_);
                }
            }
        } else if (const auto* bool_val = std::get_if<bool>(&storage_)) {
            if constexpr (std::is_same_v<t_type, bool>) {
                return *bool_val;
            } else if constexpr (detail::is_model_integer<t_type>) {
                return static_cast<t_type>(*bool_val ? 1 : 0);
            }
        } else if (const auto* bytes_val = std::get_if<ruvia::bytes>(&storage_)) {
            if constexpr (std::is_same_v<t_type, ruvia::bytes>) {
                return bytes_val->clone();
            }
        }
        const auto source_value = value();
        if (!source_value) {
            return std::nullopt;
        }
        return detail::convert_text<t_type>(*source_value);
    }

    template <std::same_as<std::string_view> t_type>
    [[nodiscard]] std::optional<t_type> as() const& noexcept RUVIA_LIFETIMEBOUND {
        return value();
    }

    template <std::same_as<byte_view> t_type>
    [[nodiscard]] std::optional<t_type> as() const& noexcept RUVIA_LIFETIMEBOUND {
        return bytes();
    }

    template <typename t_type>
        requires(detail::text_scalar<t_type> || std::same_as<t_type, byte_view>)
    [[nodiscard]] std::optional<t_type> as() const&& = delete;

private:
    friend struct detail::db_result_access;
    friend class db_row;
    friend class db_rows;

    struct borrowed_tag_type final {};
    struct signed_tag_type final {};
    struct unsigned_tag_type final {};
    struct double_tag_type final {};
    struct float_tag_type final {};
    struct bool_tag_type final {};

    db_field() noexcept;
    explicit db_field(std::nullptr_t) noexcept;
    explicit db_field(std::string_view value);
    explicit db_field(std::string&& value) noexcept;
    explicit db_field(ruvia::bytes&& value) noexcept;
    db_field(borrowed_tag_type, std::string_view value) noexcept;
    db_field(signed_tag_type, std::int64_t value) noexcept;
    db_field(unsigned_tag_type, std::uint64_t value) noexcept;
    db_field(double_tag_type, double value) noexcept;
    db_field(float_tag_type, float value) noexcept;
    db_field(bool_tag_type, bool value) noexcept;
    [[nodiscard]] static db_field borrowed(std::string_view value) noexcept;

    storage_type storage_;
};

// Result of db_row::find(column). SQL permits repeated result names, so a
// lookup never picks one of several columns. value_ is meaningful only when
// status_ is found and borrows the row's field storage.
using db_field_lookup = unique_lookup<const db_field*>;

class db_row final {
public:
    db_row(db_row&& other) noexcept;
    db_row& operator=(db_row&& other) noexcept;

    db_row(const db_row&) = delete;
    db_row& operator=(const db_row&) = delete;

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] const db_field& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_field& operator[](std::size_t index) const&& = delete;
    [[nodiscard]] const db_field& operator[](std::string_view column) const& RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_field& operator[](std::string_view column) const&& = delete;
    [[nodiscard]] db_field_lookup find(std::string_view column) const& noexcept RUVIA_LIFETIMEBOUND;
    db_field_lookup find(std::string_view column) const&& = delete;
    [[nodiscard]] std::span<const std::string> column_names() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::string> column_names() const&& = delete;
    [[nodiscard]] const db_field* begin() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_field* begin() const&& = delete;
    [[nodiscard]] const db_field* end() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_field* end() const&& = delete;

private:
    friend struct detail::db_result_access;
    friend class db_rows;

    db_row() noexcept = default;
    db_row(const db_field* fields_value, std::size_t size, const std::string* column_names, std::size_t column_count) noexcept;

    std::span<const db_field> fields_{};
    std::span<const std::string> column_names_{};
};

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
    db_rows(const db_rows&) = delete;
    db_rows& operator=(const db_rows&) = delete;
    db_rows(db_rows&& other) noexcept;
    db_rows& operator=(db_rows&& other) noexcept;
    ~db_rows();

    [[nodiscard]] bool empty() const noexcept;
    [[nodiscard]] std::size_t size() const noexcept;
    [[nodiscard]] const db_row& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_row& operator[](std::size_t index) const&& = delete;
    [[nodiscard]] const db_row* begin() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_row* begin() const&& = delete;
    [[nodiscard]] const db_row* end() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_row* end() const&& = delete;
    [[nodiscard]] const db_row& front() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_row& front() const&& = delete;
    [[nodiscard]] const db_row& back() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] const db_row& back() const&& = delete;
    [[nodiscard]] std::span<const std::string> column_names() const& noexcept RUVIA_LIFETIMEBOUND;
    [[nodiscard]] std::span<const std::string> column_names() const&& = delete;

private:
    friend struct detail::db_result_access;

    struct no_raw_result_type final {};

    struct owned_raw_result_type final {
        owned_raw_result_type(void* owned_value, void (*owned_release)(void*) noexcept) noexcept :
            value_(owned_value),
            release_(owned_release) {}

        void* value_;
        void (*release_)(void*) noexcept;
    };

    db_rows() noexcept;

    std::vector<db_row> rows_;
    std::vector<db_field> fields_;
    std::vector<std::string> column_names_;
    std::variant<no_raw_result_type, owned_raw_result_type> raw_result_;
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
    // Each read has one operation deadline, including any EOF/trailing-result
    // drain needed before returning nullopt. A separate close starts its own
    // deadline. Both end no later than the stream's overall deadline
    // (db_config::transaction_timeout_), which runs from query_stream() until
    // the stream ends and also counts the time between operations; once it has
    // passed, the connection is closed and read() and close() fail with
    // backend_error_code::timeout.
    // `operation` refines the handle's options for this call only: its timeout
    // may only tighten, and a supplied token replaces the inherited one. A
    // non-positive timeout throws std::invalid_argument at the call; an
    // already-stopped token throws db_error(cancelled) and leaves the stream
    // usable. Once started, a timeout or stop request closes the connection --
    // a pooled connection interrupted mid-result is never reused -- and ends
    // the stream with db_error timeout / cancelled.
    [[nodiscard]] task<std::optional<db_row>> read(operation_options operation = {}) &;
    task<std::optional<db_row>> read(operation_options = {}) && = delete;
    [[nodiscard]] task<void> close(operation_options operation = {}) &;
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
        std::vector<db_field> fields_;
        operation_options options_;
    };

    using operation_state_type = detail::db_operation_state<lease_type>;
    using operation_guard_type = detail::db_operation_guard<lease_type>;

    struct state_type final {
        state_type(lease_type lease, std::vector<std::string> column_names) noexcept;
        std::vector<std::string> column_names_;
        operation_state_type operation_;
    };
    using state_owner_type = std::unique_ptr<state_type>;

    db_stream_result() noexcept = default;
    db_stream_result(detail::db_pool_ref_type client, std::size_t slot, std::vector<std::string> column_names, operation_options options);
    void reset() noexcept;
    // `io_metrics` is the request's counter block, or null outside a request;
    // `request_link` owns the user/request cancellation link of this stream, or
    // is null when one token alone already cancels it.
    void bind_operation_scope(::ruvia::operation_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop);
    void expire_capability() noexcept;
    static task<std::optional<db_row>> read_task(request_io_metrics* io_metrics, operation_guard_type operation, std::vector<std::string>& column_names, operation_options operation_value, stop_token request_stop);
    static task<void> close_task(request_io_metrics* io_metrics, operation_guard_type operation, operation_options operation_value, stop_token request_stop);

    // Declared before state_: the lease token links through it until state_ dies.
    std::unique_ptr<const linked_operation_options> request_link_;
    stop_token request_stop_{};
    state_owner_type state_;
    request_io_metrics* io_metrics_{nullptr};
    ::ruvia::capability_registration<&db_stream_result::expire_capability> registration_;
};

namespace detail {

// The public result objects stay backend-neutral. Concrete drivers populate
// them through this single internal access point instead of accumulating one
// friend declaration per driver.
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

    [[nodiscard]] static std::vector<db_row>& rows(db_rows& result_value) noexcept {
        return result_value.rows_;
    }

    [[nodiscard]] static std::vector<db_field>& fields(db_rows& result_value) noexcept {
        return result_value.fields_;
    }

    [[nodiscard]] static std::vector<std::string>& column_names(db_rows& result_value) noexcept {
        return result_value.column_names_;
    }

    // Leaves a result whose rows could not be kept empty, so a failed
    // materialization never hands out part of a result.
    static void clear(db_rows& result_value) noexcept {
        result_value.rows_.clear();
        result_value.fields_.clear();
        result_value.column_names_.clear();
    }

    static void own_raw_result(db_rows& result_value, void* raw, void (*release)(void*) noexcept) noexcept {
        if (raw == nullptr || release == nullptr || std::holds_alternative<db_rows::owned_raw_result_type>(result_value.raw_result_)) {
            std::terminate();
        }
        result_value.raw_result_.template emplace<db_rows::owned_raw_result_type>(raw, release);
    }

    [[nodiscard]] static db_field null_field() noexcept {
        return db_field(nullptr);
    }

    [[nodiscard]] static db_field owned_field(std::string_view value) {
        return db_field(value);
    }

    [[nodiscard]] static db_field owned_field(std::string&& value) noexcept {
        return db_field(std::move(value));
    }

    [[nodiscard]] static db_field borrowed_field(std::string_view value) noexcept {
        return db_field::borrowed(value);
    }

    [[nodiscard]] static db_field signed_field(std::int64_t value) noexcept {
        return db_field(db_field::signed_tag_type{}, value);
    }

    [[nodiscard]] static db_field unsigned_field(std::uint64_t value) noexcept {
        return db_field(db_field::unsigned_tag_type{}, value);
    }

    [[nodiscard]] static db_field double_field(double value) noexcept {
        return db_field(db_field::double_tag_type{}, value);
    }

    [[nodiscard]] static db_field float_field(float value) noexcept {
        return db_field(db_field::float_tag_type{}, value);
    }

    [[nodiscard]] static db_field bool_field(bool value) noexcept {
        return db_field(db_field::bool_tag_type{}, value);
    }

    [[nodiscard]] static db_field bytes_field(byte_view value) {
        return db_field(ruvia::bytes(value));
    }

    [[nodiscard]] static db_field bytes_field(ruvia::bytes&& value) noexcept {
        return db_field(std::move(value));
    }

    [[nodiscard]] static std::int64_t signed_value(const db_field& field) {
        return std::get<db_field::signed_scalar_type>(field.storage_).value_;
    }

    [[nodiscard]] static std::uint64_t unsigned_value(const db_field& field) {
        return std::get<db_field::unsigned_scalar_type>(field.storage_).value_;
    }

    [[nodiscard]] static double double_value(const db_field& field) {
        return std::get<db_field::double_scalar_type>(field.storage_).value_;
    }

    [[nodiscard]] static bool is_single_precision_double(const db_field& field) noexcept {
        const auto* scalar = std::get_if<db_field::double_scalar_type>(&field.storage_);
        return scalar != nullptr && scalar->single_precision_;
    }

    [[nodiscard]] static bool bool_value(const db_field& field) {
        return std::get<bool>(field.storage_);
    }

    [[nodiscard]] static bool has_owned_string(const db_field& field) noexcept {
        return std::holds_alternative<std::string>(field.storage_);
    }

    [[nodiscard]] static bool has_owned_bytes(const db_field& field) noexcept {
        return std::holds_alternative<ruvia::bytes>(field.storage_);
    }

    [[nodiscard]] static std::string take_string(db_field& field) {
        if (auto* owned = std::get_if<std::string>(&field.storage_)) {
            auto result = std::move(*owned);
            field.storage_.template emplace<std::monostate>();
            return result;
        }
        const auto view = field.value();
        if (!view) {
            throw conversion_error(conversion_error::code_type::unexpected_null, "database field is NULL");
        }
        return std::string(*view);
    }

    [[nodiscard]] static ruvia::bytes take_bytes(db_field& field) {
        if (auto* owned = std::get_if<ruvia::bytes>(&field.storage_)) {
            auto result = std::move(*owned);
            field.storage_.template emplace<std::monostate>();
            return result;
        }
        const auto view = field.bytes();
        if (!view) {
            throw conversion_error(conversion_error::code_type::unexpected_null, "database field is NULL");
        }
        return ruvia::bytes(*view);
    }

    [[nodiscard]] static std::span<db_field> row_fields(db_rows& result_value, std::size_t row_index) noexcept {
        const auto& row = result_value[row_index];
        if (row.empty()) {
            return {};
        }
        const auto offset = static_cast<std::size_t>(row.begin() - result_value.fields_.data());
        return {result_value.fields_.data() + offset, row.size()};
    }

    [[nodiscard]] static db_field& first_field(db_rows& result_value RUVIA_LIFETIMEBOUND, std::size_t row_index) {
        auto fields = row_fields(result_value, row_index);
        if (fields.empty()) {
            throw conversion_error(conversion_error::code_type::missing_column, "database scalar result has no column");
        }
        return fields.front();
    }

    [[nodiscard]] static const db_field& single_field(const db_rows& result_value RUVIA_LIFETIMEBOUND) {
        if (result_value.size() != 1) {
            throw conversion_error(conversion_error::code_type::unexpected_row_count, "database scalar query did not return exactly one row");
        }
        const auto& row = result_value.front();
        if (row.empty()) {
            throw conversion_error(conversion_error::code_type::missing_column, "database scalar result has no column");
        }
        if (row.size() != 1) {
            throw conversion_error(conversion_error::code_type::invalid_format, "database scalar query returned more than one column");
        }
        return row[std::size_t{0}];
    }
    static const db_field& single_field(const db_rows&&) = delete;

    [[nodiscard]] static db_row borrowed_row(const db_field* fields_value, std::size_t size, const std::string* column_names, std::size_t column_count) noexcept {
        return db_row(fields_value, size, column_names, column_count);
    }

    static void reserve_result(db_rows& result_value, std::size_t row_count, std::size_t field_count) {
        if (field_count != 0 && row_count > (std::numeric_limits<std::size_t>::max)() / field_count) {
            throw std::length_error("database result dimensions overflow");
        }
        result_value.rows_.reserve(row_count);
        result_value.fields_.reserve(row_count * field_count);
        result_value.column_names_.reserve(field_count);
    }

    static void append_row(db_rows& result_value, std::size_t row_start, std::size_t field_count) {
        result_value.rows_.push_back(borrowed_row(result_value.fields_.data() + row_start, field_count, result_value.column_names_.data(), result_value.column_names_.size()));
    }

    static void assign_stream_field(db_field& target, std::optional<std::string_view> value) {
        if (!value) {
            target.storage_.template emplace<std::monostate>();
            return;
        }
        if (auto* owned = std::get_if<std::string>(&target.storage_)) {
            constexpr std::size_t max_retained_capacity = 64U * 1024U;
            if (owned->capacity() > max_retained_capacity && value->size() <= max_retained_capacity / 2U) {
                std::string replacement(*value);
                owned->swap(replacement);
            } else {
                owned->assign(*value);
            }
        } else {
            target.storage_.template emplace<std::string>(*value);
        }
    }

    template <typename field_at_type>
    [[nodiscard]] static db_row materialize_stream_row(std::vector<db_field>& fields_value, const std::vector<std::string>& column_names, std::size_t field_count, field_at_type&& field_at) {
        if (fields_value.size() < field_count) {
            fields_value.reserve(field_count);
            while (fields_value.size() < field_count) {
                fields_value.push_back(null_field());
            }
        } else if (fields_value.size() > field_count) {
            while (fields_value.size() > field_count) {
                fields_value.pop_back();
            }
        }
        for (std::size_t field = 0; field < field_count; ++field) {
            assign_stream_field(fields_value[field], field_at(field));
        }
        return borrowed_row(fields_value.data(), fields_value.size(), column_names.data(), column_names.size());
    }
};

}  // namespace detail

class db_executor;
class db_transaction;
class db_transaction_operations;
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
[[nodiscard]] db_executor db_from_services(ruvia::worker_services services);
[[nodiscard]] db_executor db_from_services(ruvia::worker_services services, std::string_view alias);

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
    const auto count = rows.front()["count"].as<std::uint64_t>();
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

// Pooled executors and option views are copyable command capabilities. A
// transaction itself owns the lease and only admits mutable lvalue calls.
template <typename surface_type>
concept db_copyable_surface = std::same_as<surface_type, db_executor> || std::same_as<surface_type, db_transaction_operations>;
}  // namespace detail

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
    // Pooled reads honor query cache policy; transactions bypass shared caches.
    [[nodiscard]] task<db_rows> query(const db_query& query) const&
        requires detail::db_copyable_surface<surface_type>
    {
        return surface().registration_.attach(surface().query_task(query));
    }
    [[nodiscard]] task<db_rows> query(const db_query& query) &
        requires(!detail::db_copyable_surface<surface_type>)
    {
        return surface().registration_.attach(surface().query_task(query));
    }
    [[nodiscard]] task<db_exec_result> execute(const db_query& query) const&
        requires detail::db_copyable_surface<surface_type>
    {
        return execute_query(surface(), query);
    }
    [[nodiscard]] task<db_exec_result> execute(const db_query& query) &
        requires(!detail::db_copyable_surface<surface_type>)
    {
        return execute_query(surface(), query);
    }
    // The count statement returns one non-NULL uint64-compatible "count" column.
    // Both statements share the operation deadline and transaction lease.
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const&
        requires detail::db_copyable_surface<surface_type>
    {
        return surface().registration_.attach(surface().query_and_count_task(query, count));
    }
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) &
        requires(!detail::db_copyable_surface<surface_type>)
    {
        return surface().registration_.attach(surface().query_and_count_task(query, count));
    }

    [[nodiscard]] task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) const&
        requires detail::db_copyable_surface<surface_type>
    {
        return query_statement(surface(), sql, params);
    }
    [[nodiscard]] task<db_rows> query(std::string_view sql, std::span<const db_value> params = {}) &
        requires(!detail::db_copyable_surface<surface_type>)
    {
        return query_statement(surface(), sql, params);
    }
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_rows> query(std::string_view sql, std::initializer_list<db_value> params) & = delete;

    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) const&
        requires detail::db_copyable_surface<surface_type>
    {
        return execute_statement(surface(), sql, params);
    }
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, std::span<const db_value> params = {}) &
        requires(!detail::db_copyable_surface<surface_type>)
    {
        return execute_statement(surface(), sql, params);
    }
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) const& = delete;
    task<db_exec_result> execute(std::string_view sql, std::initializer_list<db_value> params) & = delete;

    // Bound parameters as ordinary arguments: query(sql, id, name). A caller
    // that already holds a contiguous parameter sequence passes it as a span
    // instead; a span cannot construct a db_value, so it never reaches here.
    template <typename... params_type>
        requires detail::db_copyable_surface<surface_type> && detail::db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values));
    }
    template <typename... params_type>
        requires(!detail::db_copyable_surface<surface_type>) && detail::db_parameter_pack<params_type...>
    [[nodiscard]] task<db_rows> query(std::string_view sql, params_type&&... params) & {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_statement(surface(), sql, std::span<db_value>(values));
    }

    template <typename... params_type>
        requires detail::db_copyable_surface<surface_type> && detail::db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, params_type&&... params) const& {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values));
    }
    template <typename... params_type>
        requires(!detail::db_copyable_surface<surface_type>) && detail::db_parameter_pack<params_type...>
    [[nodiscard]] task<db_exec_result> execute(std::string_view sql, params_type&&... params) & {
        db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return execute_statement(surface(), sql, std::span<db_value>(values));
    }

    // SQL literal checked at compile time: query<"SELECT ... WHERE id = ?">(id).
    // The placeholder count must equal the argument count. With the default
    // db_driver::unspecified the dialect follows the placeholders ('?' is
    // MariaDB, '$n' PostgreSQL) and a literal mixing both needs an explicit
    // driver. A dialect other than the connection's throws std::invalid_argument.
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires detail::db_copyable_surface<surface_type> && (detail::db_parameter<params_type> && ...)
    [[nodiscard]] task<db_rows> query(params_type&&... params) const& {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return query(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!detail::db_copyable_surface<surface_type>) && (detail::db_parameter<params_type> && ...)
    [[nodiscard]] task<db_rows> query(params_type&&... params) & {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return query(sql.view(), std::forward<params_type>(params)...);
    }

    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires detail::db_copyable_surface<surface_type> && (detail::db_parameter<params_type> && ...)
    [[nodiscard]] task<db_exec_result> execute(params_type&&... params) const& {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return execute(sql.view(), std::forward<params_type>(params)...);
    }
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(!detail::db_copyable_surface<surface_type>) && (detail::db_parameter<params_type> && ...)
    [[nodiscard]] task<db_exec_result> execute(params_type&&... params) & {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(surface().query_driver());
        return execute(sql.view(), std::forward<params_type>(params)...);
    }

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
    using surface_reference = std::conditional_t<detail::db_copyable_surface<surface_type>, const surface_type&, surface_type&>;
    [[nodiscard]] surface_reference surface() const& noexcept
        requires detail::db_copyable_surface<surface_type>
    {
        return static_cast<surface_reference>(*this);
    }
    [[nodiscard]] surface_reference surface() & noexcept
        requires(!detail::db_copyable_surface<surface_type>)
    {
        return static_cast<surface_reference>(*this);
    }
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params);
    [[nodiscard]] static task<db_rows> query_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<const db_value> params);
    [[nodiscard]] static task<db_exec_result> execute_statement(surface_reference receiver, std::string_view sql, std::span<db_value> params);
    // Compiled db_query that returns no rows.
    [[nodiscard]] static task<db_exec_result> execute_query(surface_reference receiver, const db_query& query);
};

// Statement and completion operations are lazy. Inputs are owned before the
// entry returns, so cold operations may be prepared while a statement runs.
// Only starting overlapping operations throws std::logic_error; that rejected
// operation does not abort the statement already holding the transaction.
//
// The transaction holds its connection under db_config::transaction_timeout_,
// counted from begin_transaction() holding the connection, including the time
// between operations. Each operation runs under the earlier of its own
// deadline and the remaining transaction time. Once that has passed while no
// operation runs, the connection is closed, so the server rolls back and
// releases the transaction's locks; the next operation (commit() and
// rollback() included) fails with backend_error_code::timeout and ends the
// transaction.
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

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() & RUVIA_LIFETIMEBOUND;
    template <typename entity_type>
    db_repository<entity_type> repository() && = delete;

    [[nodiscard]] task<void> commit(operation_options options = {}) &;
    task<void> commit(operation_options = {}) && = delete;
    [[nodiscard]] task<void> rollback(operation_options options = {}) &;
    task<void> rollback(operation_options = {}) && = delete;
    [[nodiscard]] task<void> savepoint(std::string_view name, operation_options options = {}) &;
    task<void> savepoint(std::string_view, operation_options = {}) && = delete;
    [[nodiscard]] task<void> rollback_to_savepoint(std::string_view name, operation_options options = {}) &;
    task<void> rollback_to_savepoint(std::string_view, operation_options = {}) && = delete;
    [[nodiscard]] task<void> release_savepoint(std::string_view name, operation_options options = {}) &;
    task<void> release_savepoint(std::string_view, operation_options = {}) && = delete;

    // Runs `fn()` inside a named savepoint: releases the savepoint on normal
    // completion, or rolls back to and releases the savepoint before rethrowing
    // if `fn()` fails while the transaction remains active.
    template <typename fn_type, typename result_type = typename std::invoke_result_t<fn_type&>::value_type>
        requires std::same_as<std::invoke_result_t<fn_type&>, task<result_type>>
    [[nodiscard]] task<result_type> in_savepoint(std::string_view name, fn_type fn, operation_options options = {}) & {
        registration_.require_active();
        return registration_.attach(run_in_savepoint<fn_type, result_type>(*state_, operation_guard_type(state_->operation_), std::string(name), std::move(fn), std::move(options)));
    }
    template <typename fn_type>
    auto in_savepoint(std::string_view, fn_type, operation_options = {}) && = delete;
    [[nodiscard]] task<void> notify(std::string_view channel, std::string_view payload = {}, operation_options options = {}) &;
    task<void> notify(std::string_view, std::string_view = {}, operation_options = {}) && = delete;
    [[nodiscard]] task<void> advisory_lock(std::int64_t key, operation_options options = {}) &;
    task<void> advisory_lock(std::int64_t, operation_options = {}) && = delete;
    [[nodiscard]] task<void> advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) &;
    task<void> advisory_lock(std::int32_t, std::int32_t, operation_options = {}) && = delete;
    [[nodiscard]] task<void> advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) &;
    task<void> advisory_lock(std::string_view, std::int64_t = 0, operation_options = {}) && = delete;
    [[nodiscard]] task<bool> try_advisory_lock(std::int64_t key, operation_options options = {}) &;
    task<bool> try_advisory_lock(std::int64_t, operation_options = {}) && = delete;
    [[nodiscard]] task<bool> try_advisory_lock(std::int32_t class_id, std::int32_t object_id, operation_options options = {}) &;
    task<bool> try_advisory_lock(std::int32_t, std::int32_t, operation_options = {}) && = delete;
    [[nodiscard]] task<bool> try_advisory_lock(std::string_view key, std::int64_t seed = 0, operation_options options = {}) &;
    task<bool> try_advisory_lock(std::string_view, std::int64_t = 0, operation_options = {}) && = delete;
    [[nodiscard]] task<void> declare_cursor(std::string_view name, std::string_view sql, std::span<const db_value> params = {}, bool scroll = false, operation_options options = {}) &;
    task<void> declare_cursor(std::string_view, std::string_view, std::span<const db_value> = {}, bool = false, operation_options = {}) && = delete;
    task<void> declare_cursor(std::string_view, std::string_view, std::initializer_list<db_value>, bool = false, operation_options = {}) & = delete;
    task<void> declare_cursor(std::string_view, std::string_view, std::initializer_list<db_value>, bool = false, operation_options = {}) && = delete;
    [[nodiscard]] task<db_rows> fetch_cursor(std::string_view name, std::uint64_t count = 1, operation_options options = {}) &;
    task<db_rows> fetch_cursor(std::string_view, std::uint64_t = 1, operation_options = {}) && = delete;
    [[nodiscard]] task<void> close_cursor(std::string_view name, operation_options options = {}) &;
    task<void> close_cursor(std::string_view, operation_options = {}) && = delete;

private:
    friend class db_executor;
    friend class db_command_set<db_transaction>;
    friend class db_transaction_operations;
    friend class db_statement_runner;

    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] task<db_rows> start_query(std::string sql, std::vector<db_value> params, operation_options options = {});
    [[nodiscard]] task<db_exec_result> start_execute(std::string sql, std::vector<db_value> params, operation_options options = {});
    [[nodiscard]] task<db_rows> query_task(const db_query& query, operation_options options = {});
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count, operation_options options = {});
    template <typename driver_type>
    friend class detail::db_pool;

    struct lease_type final {
        lease_type(detail::db_pool_ref_type client, std::size_t slot, operation_options options) noexcept;
        void abort() noexcept;

        detail::db_pool_ref_type client_;
        std::size_t slot_;
        operation_options options_;
        std::vector<std::string> savepoints_{};
    };

    using operation_state_type = detail::db_operation_state<lease_type>;
    using operation_guard_type = detail::db_operation_guard<lease_type>;

    struct state_type final {
        state_type(db_transaction& owner, lease_type lease) noexcept :
            owner_(&owner),
            operation_(std::move(lease)) {}

        db_transaction* owner_;
        operation_state_type operation_;
    };

    using state_owner_type = std::unique_ptr<state_type>;

    enum class savepoint_op : std::uint8_t {
        none,
        create,
        rollback_to,
        release,
    };

    db_transaction(detail::db_pool_ref_type client, std::size_t slot, operation_options options);
    template <typename result_type, bool exec_statement>
    task<result_type> run_statement(std::string sql, std::vector<db_value> params, operation_options options = {}, savepoint_op sp_op = savepoint_op::none, std::string savepoint_name = {});
    // `io_metrics` is the request's counter block, or null outside a request.
    template <typename result_type, bool exec_statement>
    static task<result_type> statement_task(std::string sql, std::vector<db_value> params, request_io_metrics* io_metrics, operation_guard_type operation, operation_options options, stop_token request_stop, savepoint_op sp_op, std::string savepoint_name);
    template <bool commit_lease>
    static task<void> finish_task(request_io_metrics* io_metrics, operation_guard_type operation, operation_options options, stop_token request_stop);
    // A command naming one identifier: SAVEPOINT, RELEASE, CLOSE and the like.
    task<void> run_identifier_command(std::string_view prefix, std::string_view name, operation_options options, savepoint_op sp_op = savepoint_op::none);
    template <typename fn_type, typename result_type>
    static task<result_type> run_in_savepoint(state_type& state, operation_guard_type pending, std::string name, fn_type fn, operation_options options) {
        // Keep the state borrowed across the callback without taking its
        // operation right: the callback can move the owner and run statements.
        operation_guard_type borrow(std::move(pending));
        co_await state.owner_->savepoint(name, options);
        std::exception_ptr failure;
        try {
            if constexpr (std::is_void_v<result_type>) {
                co_await std::invoke(fn);
                if (state.operation_.active()) {
                    co_await state.owner_->release_savepoint(name, options);
                }
                co_return;
            } else {
                auto result = co_await std::invoke(fn);
                if (state.operation_.active()) {
                    co_await state.owner_->release_savepoint(name, options);
                }
                co_return result;
            }
        } catch (...) {
            failure = std::current_exception();
        }
        if (state.operation_.active()) {
            try {
                co_await state.owner_->rollback_to_savepoint(name, options);
                if (state.operation_.active()) {
                    co_await state.owner_->release_savepoint(name, options);
                }
            } catch (...) {
                // Failed savepoint recovery leaves uncommitted partial work on
                // the connection; retire the transaction lease immediately.
                if (state.operation_.active()) {
                    borrow.start();
                    borrow.lease().abort();
                    borrow.finish_closed();
                }
            }
        }
        std::rethrow_exception(failure);
    }
    void require_postgresql_transaction(std::string_view feature) const;
    task<void> query_void_prepared(std::string_view sql, std::span<const db_value> params, operation_options options);
    task<bool> query_bool_prepared(std::string_view sql, std::span<const db_value> params, operation_options options);
    void reset() noexcept;
    void bind_operation_scope(::ruvia::operation_scope& scope, request_io_metrics* io_metrics, std::unique_ptr<const linked_operation_options> request_link, stop_token request_stop);
    void expire_capability() noexcept;

    [[nodiscard]] detail::db_query_backend query_backend(const lease_type& lease) const;
    template <bool with_count>
    static task<detail::db_query_result<with_count>> query_plan_prepared(detail::db_query_plan plan, detail::db_query_backend backend, operation_guard_type operation, operation_options options, stop_token request_stop);
    // Declared before state_: the lease token links through it until state_ dies.
    std::unique_ptr<const linked_operation_options> request_link_;
    state_owner_type state_;
    request_io_metrics* io_metrics_{nullptr};
    stop_token request_stop_;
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
        registration_(other.registration_) {
        ++transaction_->option_borrows_;
    }
    db_transaction_operations& operator=(const db_transaction_operations&) = delete;
    ~db_transaction_operations() {
        --transaction_->option_borrows_;
    }
    [[nodiscard]] db_transaction_operations with_options(operation_options options) const {
        registration_.require_active();
        return db_transaction_operations(*transaction_, override_operation_options(options_, std::move(options)));
    }
    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

private:
    friend class db_transaction;
    friend class db_command_set<db_transaction_operations>;
    friend class db_statement_runner;

    db_transaction_operations(db_transaction& transaction, operation_options options) noexcept :
        transaction_(&transaction),
        options_(std::move(options)),
        registration_(transaction.registration_) {
        ++transaction_->option_borrows_;
    }
    [[nodiscard]] db_driver query_driver() const {
        return transaction_->query_driver();
    }
    [[nodiscard]] task<db_rows> start_query(std::string sql, std::vector<db_value> params) const {
        return transaction_->start_query(std::move(sql), std::move(params), options_);
    }
    [[nodiscard]] task<db_exec_result> start_execute(std::string sql, std::vector<db_value> params) const {
        return transaction_->start_execute(std::move(sql), std::move(params), options_);
    }
    [[nodiscard]] task<db_rows> query_task(const db_query& query) const {
        return transaction_->query_task(query, options_);
    }
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count) const {
        return transaction_->query_and_count_task(query, count, options_);
    }

    db_transaction* transaction_;
    operation_options options_;
    ::ruvia::capability_registration<&db_transaction::expire_capability>& registration_;
};

class db_query_result_cache final {
public:
    db_query_result_cache(const db_query_result_cache& other) noexcept;
    db_query_result_cache& operator=(const db_query_result_cache&) = delete;
    // Removes the entries cached under each id passed to cache(), including the
    // get_first/get_exists/get_count results a repository builder derived from it.
    [[nodiscard]] task<void> remove(std::span<const std::string_view> ids) const;
    template <typename... ids_type>
        requires(sizeof...(ids_type) > 0 && (std::convertible_to<ids_type&&, std::string_view> && ...))
    [[nodiscard]] task<void> remove(ids_type&&... ids) const {
        const std::string_view views[]{std::string_view(ids)...};
        return remove(std::span<const std::string_view>(views));
    }
    task<void> remove(std::initializer_list<std::string_view>) const = delete;
    [[nodiscard]] task<void> clear() const;

private:
    friend class db_executor;
    db_query_result_cache(detail::db_query_cache_state& state_value, ::ruvia::operation_scope& scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop) noexcept;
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
    [[nodiscard]] const worker_ref& worker() const& RUVIA_LIFETIMEBOUND;
    const worker_ref& worker() const&& = delete;
    [[nodiscard]] db_query_result_cache query_result_cache() const;

    template <typename entity_type>
    [[nodiscard]] db_repository<entity_type> repository() const;

    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, std::span<const db_value> params = {}) const;
    task<db_stream_result> query_stream(std::string_view sql, std::initializer_list<db_value> params) const = delete;
    // The variadic and compile-time-checked forms of db_command_set, for a
    // streamed result.
    template <fixed_string sql, db_driver driver = db_driver::unspecified, typename... params_type>
        requires(detail::db_parameter<params_type> && ...)
    [[nodiscard]] task<db_stream_result> query_stream(params_type&&... params) const {
        detail::validate_db_sql_literal<sql, driver, sizeof...(params_type)>(query_driver());
        return query_stream(sql.view(), std::forward<params_type>(params)...);
    }

    template <typename... params_type>
        requires detail::db_parameter_pack<params_type...>
    [[nodiscard]] task<db_stream_result> query_stream(std::string_view sql, params_type&&... params) const {
        const db_value values[]{detail::make_immediate_db_parameter(std::forward<params_type>(params))...};
        return query_stream(sql, std::span<const db_value>(values));
    }

    [[nodiscard]] task<db_transaction> begin_transaction(db_transaction_options options = {}) const;

    // Runs `fn(tx)` inside a newly opened transaction, committing automatically
    // if `tx` is still active when `fn` returns, or rolling back if `fn` throws
    // while `tx` remains active.
    template <typename fn_type, typename result_type = typename std::invoke_result_t<fn_type&, db_transaction&>::value_type>
        requires std::same_as<std::invoke_result_t<fn_type&, db_transaction&>, task<result_type>>
    [[nodiscard]] task<result_type> in_transaction(fn_type fn, db_transaction_options options = {}) const {
        registration_.require_active();
        return registration_.attach(run_in_transaction<fn_type, result_type>(*this, std::move(fn), std::move(options)));
    }

    [[nodiscard]] task<void> notify(std::string_view channel, std::string_view payload = {}) const;

private:
    template <typename fn_type, typename result_type>
    static task<result_type> run_in_transaction(db_executor executor, fn_type fn, db_transaction_options options) {
        auto tx = co_await executor.begin_transaction(std::move(options));
        std::exception_ptr failure;
        if constexpr (std::is_void_v<result_type>) {
            try {
                co_await std::invoke(fn, tx);
            } catch (...) {
                failure = std::current_exception();
            }
            if (failure == nullptr) {
                if (tx.active()) {
                    co_await tx.commit();
                }
                co_return;
            }
        } else {
            std::optional<result_type> result;
            try {
                result.emplace(co_await std::invoke(fn, tx));
            } catch (...) {
                failure = std::current_exception();
            }
            if (failure == nullptr) {
                if (tx.active()) {
                    co_await tx.commit();
                }
                co_return std::move(*result);
            }
        }
        if (tx.active()) {
            try {
                co_await tx.rollback();
            } catch (...) {
                if (tx.active()) {
                    tx.reset();
                }
            }
        }
        std::rethrow_exception(failure);
    }
    friend class detail::db_registry;
    friend class db_command_set<db_executor>;
    friend class db_statement_runner;

    [[nodiscard]] db_driver query_driver() const;
    [[nodiscard]] task<db_rows> start_query(std::string sql, std::vector<db_value> params) const;
    [[nodiscard]] task<db_exec_result> start_execute(std::string sql, std::vector<db_value> params) const;
    [[nodiscard]] task<db_rows> query_task(const db_query& query) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count_task(const db_query& query, const db_query& count) const;

    // cache is nullptr when the alias has no query cache; without Redis
    // support it is always nullptr. `io_metrics` is the request's counter
    // block, or null outside a request.
    db_executor(detail::db_pool_ref_type client, ::ruvia::operation_scope& operation_scope, request_io_metrics* io_metrics, detail::db_query_cache_state* cache) noexcept;
    [[nodiscard]] detail::db_query_backend query_backend() const;
    static task<db_stream_result> query_stream_prepared(detail::db_pool_ref_type client, std::string sql, std::vector<db_value> params, ::ruvia::operation_scope& operation_scope, request_io_metrics* io_metrics, operation_options options, stop_token request_stop);
    static task<db_transaction> begin_transaction_prepared(detail::db_query_backend backend, ::ruvia::operation_scope& operation_scope, operation_options operation_options, stop_token request_stop, db_transaction_options transaction_options);

    detail::db_query_cache_state* cache_{nullptr};
    detail::db_pool_ref_type client_;
    request_io_metrics* io_metrics_{nullptr};
    operation_options options_;
    // The caller request's cancellation, linked into every operation; empty
    // outside a request.
    stop_token request_stop_;
    friend db_executor detail::db_from_services(ruvia::worker_services);
    friend db_executor detail::db_from_services(ruvia::worker_services, std::string_view);
    [[nodiscard]] db_executor bind_caller_scope(::ruvia::operation_scope& scope, request_io_metrics* io_metrics, const stop_token& stop_token_value) &&;
    void expire_capability() noexcept;
    ::ruvia::capability_registration<&db_executor::expire_capability> registration_;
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
    [[nodiscard]] task<db_rows> query(const db_query& query) const;
    [[nodiscard]] task<db_exec_result> execute(const db_query& query) const;
    [[nodiscard]] task<db_exec_result> execute_prepared(std::string sql) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> query_and_count(const db_query& query, const db_query& count) const;
    void require_streamable() const;
    [[nodiscard]] task<db_stream_result> query_stream_prepared(std::string sql, std::vector<db_value> params) const;

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<result_type> query_mapped(const db_query& query, mapper_type mapper) const {
        auto prepared = start_query_task(query);
        auto mapped = detail::map_db_query<result_type>(std::move(prepared), std::move(mapper));
        return operation_scope().attach(std::move(mapped));
    }

    template <typename result_type, typename mapper_type>
    [[nodiscard]] task<std::pair<result_type, std::uint64_t>> query_mapped_and_count(const db_query& query, const db_query& count, mapper_type mapper) const {
        auto prepared = start_query_and_count_task(query, count);
        auto mapped = detail::map_db_query_and_count<result_type>(std::move(prepared), std::move(mapper));
        return operation_scope().attach(std::move(mapped));
    }

private:
    [[nodiscard]] task<db_rows> start_query_task(const db_query& query) const;
    [[nodiscard]] task<std::pair<db_rows, std::uint64_t>> start_query_and_count_task(const db_query& query, const db_query& count) const;
    [[nodiscard]] ::ruvia::operation_scope& operation_scope() const;

    std::variant<db_executor, db_transaction*, db_transaction_operations> target_;
};

#ifdef RUVIA_ENABLE_DATABASE
// One database pool bound to one Ruvia event loop. It is the standalone
// counterpart of worker_services_access::db(): application-created and attached workers use
// the same worker-local backend without an HTTP application or a special context.
class db_client final {
public:
    db_client(event_loop loop, const db_config& config);
    // Cache operations delegate to a caller-supplied db_query_cache_store on
    // the same worker. Shut this client down before retiring the store's dependencies.
    db_client(event_loop loop, const db_config& config, std::shared_ptr<db_query_cache_store> cache_store, const db_cache_config& cache_policy);
#ifdef RUVIA_ENABLE_REDIS
    // Cache operations borrow an existing Redis capability on the same worker.
    // Connect Redis first and shut this client down before its Redis owner.
    db_client(event_loop loop, const db_config& config, const redis_executor& cache_store, const db_cache_config& cache_policy);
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
    // instead of calling db() per command. Like worker_services_access::db(), the handle
    // carries no operation options; derive them with with_options().
    [[nodiscard]] db_executor db() const& RUVIA_LIFETIMEBOUND;
    db_executor db() const&& = delete;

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
    std::shared_ptr<detail::db_client_state> state_;
};

// Registers a worker-local SQL database pool on `app` or `test_app`. Pass
// nullptr to clear all registered database aliases before the host starts.
application& use_db(application& app RUVIA_LIFETIMEBOUND, db_registration_config config);
application& use_db(application&&, db_registration_config) = delete;
application& use_db(application& app RUVIA_LIFETIMEBOUND, db_config config);
application& use_db(application&&, db_config) = delete;
application& use_db(application& app RUVIA_LIFETIMEBOUND, std::nullptr_t);
application& use_db(application&&, std::nullptr_t) = delete;

test_app& use_db(test_app& app RUVIA_LIFETIMEBOUND, db_registration_config config);
test_app& use_db(test_app&&, db_registration_config) = delete;
test_app& use_db(test_app& app RUVIA_LIFETIMEBOUND, db_config config);
test_app& use_db(test_app&&, db_config) = delete;
test_app& use_db(test_app& app RUVIA_LIFETIMEBOUND, std::nullptr_t);
test_app& use_db(test_app&&, std::nullptr_t) = delete;

// Lends a caller-owned standalone db_client to a standalone router or test_app.
router& bind_db(router& target RUVIA_LIFETIMEBOUND, std::string_view alias, const db_client& client);
router& bind_db(router&&, std::string_view, const db_client&) = delete;
router& bind_db(router&, std::string_view, const db_client&&) = delete;

test_app& bind_db(test_app& target RUVIA_LIFETIMEBOUND, std::string_view alias, const db_client& client);
test_app& bind_db(test_app&&, std::string_view, const db_client&) = delete;
test_app& bind_db(test_app&, std::string_view, const db_client&&) = delete;

namespace detail {

struct db_capability_installer final {
    db_registration_config config_;

    void operator()(application& app) && {
        use_db(app, std::move(config_));
    }
    void operator()(test_app& app) && {
        use_db(app, std::move(config_));
    }
    void operator()(application&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;
};

struct db_capability_clear_installer final {
    void operator()(application& app) && {
        use_db(app, nullptr);
    }
    void operator()(test_app& app) && {
        use_db(app, nullptr);
    }
    void operator()(application&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;
};

struct borrowed_db_installer final {
    std::string_view alias_;
    const db_client* client_;

    void operator()(::ruvia::router& target) && {
        bind_db(target, alias_, *client_);
    }
    void operator()(test_app& target) && {
        bind_db(target, alias_, *client_);
    }
    void operator()(::ruvia::router&) & = delete;
    void operator()(test_app&) & = delete;
    void operator&() const = delete;
};

}  // namespace detail

// Immediate host installers for fluent `host.install(use_db(...))` and
// `host.install(bind_db(...))` chaining.
[[nodiscard]] inline detail::db_capability_installer use_db(db_registration_config config) noexcept {
    return detail::db_capability_installer{std::move(config)};
}
[[nodiscard]] inline detail::db_capability_installer use_db(db_config config) noexcept {
    return detail::db_capability_installer{db_registration_config{.config_ = std::move(config)}};
}
[[nodiscard]] inline detail::db_capability_clear_installer use_db(std::nullptr_t) noexcept {
    return {};
}
[[nodiscard]] inline detail::borrowed_db_installer bind_db(std::string_view alias, const db_client& client RUVIA_LIFETIMEBOUND) noexcept {
    return detail::borrowed_db_installer{alias, &client};
}
detail::borrowed_db_installer bind_db(std::string_view, const db_client&&) = delete;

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
#endif

}  // namespace ruvia
