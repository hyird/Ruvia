#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <ratio>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/borrowed_text.h"
#include "ruvia/byte_view.h"
#include "ruvia/checked_integer.h"
#include "ruvia/http_date.h"
#include "ruvia/utf8.h"

// Model scalar value types shared by RUVIA_MODEL, SQL entities and Redis entities.
// Owning values (except output-only model_string_view): native C++ scalars (bool, int8_t..int64_t,
// uint8_t..uint64_t, float, double), std::string, std::vector<std::byte>,
// ruvia::uuid (RFC 9562), ruvia::decimal, std::chrono time/date aliases, and RUVIA_ENUM.

namespace ruvia {

class model_string_view;

enum class bytes_encoding : std::uint8_t {
    base64,
    base64url,
    hex,
};

using utc_seconds = std::chrono::sys_seconds;
using utc_milliseconds = std::chrono::sys_time<std::chrono::milliseconds>;
using utc_microseconds = std::chrono::sys_time<std::chrono::microseconds>;
using civil_date = std::chrono::year_month_day;

template <typename t_type>
concept ruvia_model = requires { typename std::remove_cvref_t<t_type>::ruvia_model_schema_type; };

}  // namespace ruvia

namespace ruvia::detail {

template <typename>
inline constexpr bool always_false = false;

template <typename t_type>
inline constexpr bool is_model_integer = standard_integer<std::remove_cvref_t<t_type>>;

template <typename t_type>
inline constexpr bool is_model_floating = std::is_same_v<std::remove_cvref_t<t_type>, float> || std::is_same_v<std::remove_cvref_t<t_type>, double>;

template <typename t_type>
inline constexpr bool is_model_scalar = std::is_same_v<std::remove_cvref_t<t_type>, bool> || is_model_integer<t_type> || is_model_floating<t_type>;

template <typename t_type>
inline constexpr bool is_model = ruvia_model<t_type>;

// Open container and dynamic-JSON traits specialized by model_containers.h and json_value.h.
template <typename t_type>
struct ruvia_array_traits final : std::false_type {};

template <typename t_type>
inline constexpr bool is_ruvia_array = ruvia_array_traits<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
struct ruvia_boxed_array_traits final : std::false_type {};

template <typename t_type>
inline constexpr bool is_ruvia_boxed_array = ruvia_boxed_array_traits<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
struct model_output_traits : std::false_type {};

template <typename t_type>
inline constexpr bool is_model_span = false;

template <typename element_type, std::size_t extent>
inline constexpr bool is_model_span<std::span<const element_type, extent>> = true;

template <typename t_type>
inline constexpr bool is_model_sequence = is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type> || is_model_span<std::remove_cvref_t<t_type>>;

template <typename t_type>
inline constexpr bool is_model_output_view = is_model_span<std::remove_cvref_t<t_type>>;

template <typename t_type>
inline constexpr bool is_model_output_only = std::same_as<std::remove_cvref_t<t_type>, model_string_view> || is_model_output_view<std::remove_cvref_t<t_type>> || model_output_traits<std::remove_cvref_t<t_type>>::value;

// Check the source before an implicit conversion can hide a temporary owner.
// Requiring an implicit span conversion also avoids unchecked narrowing to a fixed extent.
template <typename value_type, typename source_type>
concept model_view_source = (is_model_span<value_type> && std::ranges::borrowed_range<source_type> && std::convertible_to<source_type, value_type>) ||
    (!is_model_span<value_type> && (std::is_lvalue_reference_v<source_type> || std::same_as<std::remove_cvref_t<source_type>, value_type>) && std::constructible_from<value_type, source_type>);

template <typename value_type, typename... args>
concept safe_model_arguments = (!is_model_output_only<value_type> || std::constructible_from<value_type, args...> ||
                                   (sizeof...(args) == 1 && (std::same_as<std::remove_cvref_t<args>, value_type> && ...))) &&
    (!is_model_output_view<value_type> || (sizeof...(args) == 0 && std::default_initializable<value_type>) ||
        (sizeof...(args) == 1 && (model_view_source<value_type, args> && ...)));

template <typename t_type>
struct is_optional_type final : std::false_type {};
template <typename inner_type>
struct is_optional_type<std::optional<inner_type>> final : std::true_type {
    using value_type = inner_type;
};
template <typename t_type>
inline constexpr bool is_optional_v = is_optional_type<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
[[nodiscard]] bool model_values_equal(const t_type& left, const t_type& right) {
    if constexpr (is_optional_v<t_type>) {
        if (left.has_value() != right.has_value()) {
            return false;
        }
        return !left.has_value() || model_values_equal(*left, *right);
    } else if constexpr (is_model_span<t_type>) {
        return std::equal(left.begin(), left.end(), right.begin(), right.end(), model_values_equal<typename t_type::value_type>);
    } else if constexpr (requires { model_output_traits<t_type>::equal(left, right); }) {
        return model_output_traits<t_type>::equal(left, right);
    } else {
        return left == right;
    }
}

template <typename t_type>
struct ruvia_map_traits final : std::false_type {};

template <typename t_type>
inline constexpr bool is_ruvia_map = ruvia_map_traits<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
struct ruvia_json_value_traits final : std::false_type {};

template <typename t_type>
inline constexpr bool is_ruvia_json_value = ruvia_json_value_traits<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
struct ruvia_json_object_traits final : std::false_type {};

template <typename t_type>
inline constexpr bool is_ruvia_json_object = ruvia_json_object_traits<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
struct tagged_variant_traits final : std::false_type {};

template <typename t_type>
inline constexpr bool is_tagged_variant = tagged_variant_traits<std::remove_cvref_t<t_type>>::value;

template <typename target_type, typename input_type>
[[nodiscard]] constexpr target_type checked_model_integer(input_type input) {
    if (!std::in_range<target_type>(input)) {
        throw std::out_of_range("model integer value is out of range");
    }
    return static_cast<target_type>(input);
}

template <typename target_type, std::floating_point input_type>
[[nodiscard]] target_type checked_model_float(input_type input) noexcept((std::numeric_limits<input_type>::max)() <= (std::numeric_limits<target_type>::max)()) {
    constexpr auto source_max = (std::numeric_limits<input_type>::max)();
    constexpr auto target_max = (std::numeric_limits<target_type>::max)();
    if constexpr (source_max > target_max) {
        if ((input > target_max || input < -target_max) && input <= source_max && input >= -source_max) {
            throw std::out_of_range("model floating value is out of range");
        }
#if defined(_MSC_VER) && !defined(__clang__)
        // Prevent MSVC from folding the narrowing cast for rejected constants (C4756).
        const volatile input_type checked_input = input;
        const auto narrowed = static_cast<target_type>(checked_input);
#else
        const auto narrowed = static_cast<target_type>(input);
#endif
        if (narrowed == 0 && input != 0) {
            throw std::out_of_range("model floating value is out of range");
        }
        return narrowed;
    } else {
        return static_cast<target_type>(input);
    }
}

template <typename target_type, typename input_type>
[[nodiscard]] target_type checked_model_scalar(input_type input) {
    if constexpr (std::same_as<target_type, bool>) {
        static_assert(std::same_as<input_type, bool>, "bool fields require an exact bool value");
        return input;
    } else if constexpr (is_model_integer<target_type>) {
        static_assert(is_model_integer<input_type>, "integer fields require a standard integer value");
        return checked_model_integer<target_type>(input);
    } else {
        static_assert(std::floating_point<target_type>);
        if constexpr (std::floating_point<input_type>) {
            return checked_model_float<target_type>(input);
        } else {
            static_assert(is_model_integer<input_type>, "floating-point fields require a floating-point or standard integer value");
            return static_cast<target_type>(input);
        }
    }
}

template <typename t_type>
[[nodiscard]] std::remove_cvref_t<t_type> clone_model_value(t_type&& value) {
    using value_type = std::remove_cvref_t<t_type>;
    if constexpr (std::is_lvalue_reference_v<t_type&&> || std::is_const_v<std::remove_reference_t<t_type>>) {
        if constexpr (is_optional_v<value_type>) {
            using inner_type = typename is_optional_type<value_type>::value_type;
            if (!value.has_value()) {
                return std::nullopt;
            }
            return std::optional<inner_type>(std::in_place, clone_model_value(*value));
        } else if constexpr (requires(const value_type& source) { source.clone(); }) {
            return value.clone();
        } else {
            return value;
        }
    } else {
        return std::move(value);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

// Output only. Moving or cloning a model copies this view, never the referenced bytes.
// The caller keeps the external storage stable until serialization completes.
class model_string_view final {
public:
    constexpr model_string_view() noexcept = default;
    constexpr explicit model_string_view(borrowed_text text) noexcept :
        value_(text.view()) {}

    [[nodiscard]] constexpr std::string_view view() const noexcept {
        return value_;
    }
    [[nodiscard]] constexpr const char* data() const noexcept {
        return value_.data();
    }
    [[nodiscard]] constexpr std::size_t size() const noexcept {
        return value_.size();
    }
    [[nodiscard]] constexpr bool empty() const noexcept {
        return value_.empty();
    }
    constexpr operator std::string_view() const noexcept {
        return value_;
    }
    friend constexpr bool operator==(model_string_view, model_string_view) noexcept = default;

private:
    std::string_view value_;
};

// RFC 9562 128-bit UUID value type. Canonical text representation is 36-byte
// lowercase 8-4-4-4-12 hexadecimal; input parsing accepts ASCII hex case-insensitively.
class uuid final {
public:
    static constexpr std::size_t byte_size = 16;
    static constexpr std::size_t text_size = 36;

    constexpr uuid() noexcept = default;

    explicit constexpr uuid(std::span<const std::byte, byte_size> octets) noexcept {
        std::ranges::copy(octets, bytes_.begin());
    }

    template <std::convertible_to<byte_view> bytes_type>
        requires(!std::convertible_to<bytes_type&&, std::span<const std::byte, byte_size>>)
    explicit constexpr uuid(bytes_type&& octets) {
        const byte_view view(std::forward<bytes_type>(octets));
        const auto parsed = try_from_value(view);
        if (!parsed) {
            throw std::invalid_argument("uuid requires 16 octets");
        }
        *this = *parsed;
    }

    explicit constexpr uuid(std::string_view text) {
        const auto parsed = try_parse(text);
        if (!parsed) {
            throw std::invalid_argument("invalid RFC 9562 UUID text");
        }
        *this = *parsed;
    }

    [[nodiscard]] static constexpr std::optional<uuid> try_from_value(byte_view octets) noexcept {
        if (octets.size() != byte_size) {
            return std::nullopt;
        }
        uuid result;
        std::ranges::copy(octets, result.bytes_.begin());
        return result;
    }

    [[nodiscard]] static constexpr std::optional<uuid> try_parse(std::string_view text) noexcept {
        if (text.size() != text_size || text[8] != '-' || text[13] != '-' || text[18] != '-' || text[23] != '-') {
            return std::nullopt;
        }
        uuid result;
        std::size_t out = 0;
        for (std::size_t i = 0; i < text_size;) {
            if (i == 8 || i == 13 || i == 18 || i == 23) {
                ++i;
                continue;
            }
            const int hi = decode_hex_nibble(text[i]);
            const int lo = decode_hex_nibble(text[i + 1]);
            if ((hi | lo) < 0) {
                return std::nullopt;
            }
            result.bytes_[out++] = static_cast<std::byte>((hi << 4) | lo);
            i += 2;
        }
        return result;
    }

    [[nodiscard]] constexpr std::span<const std::byte, byte_size> bytes() const& noexcept RUVIA_LIFETIMEBOUND {
        return bytes_;
    }
    std::span<const std::byte, byte_size> bytes() const&& = delete;

    [[nodiscard]] constexpr bool is_nil() const noexcept {
        for (const auto b : bytes_) {
            if (b != std::byte{0}) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] constexpr std::uint8_t version() const noexcept {
        return static_cast<std::uint8_t>(bytes_[6]) >> 4;
    }

    [[nodiscard]] constexpr std::string_view format_to(std::span<char, text_size> buffer RUVIA_LIFETIMEBOUND) const noexcept {
        std::size_t out = 0;
        for (std::size_t i = 0; i < byte_size; ++i) {
            if (i == 4 || i == 6 || i == 8 || i == 10) {
                buffer[out++] = '-';
            }
            const auto b = static_cast<unsigned char>(bytes_[i]);
            buffer[out++] = lower_hex_digit(b >> 4);
            buffer[out++] = lower_hex_digit(b);
        }
        return std::string_view(buffer.data(), text_size);
    }

    void append_to(std::string& output) const;
    [[nodiscard]] std::string to_string() const;

    // Generates a time-ordered RFC 9562 UUIDv7 using 48-bit Unix epoch
    // milliseconds and 74 bits of CSPRNG entropy. Throws std::runtime_error if
    // the CSPRNG fails.
    [[nodiscard]] static uuid generate_v7();

    [[nodiscard]] friend constexpr auto operator<=>(const uuid& left, const uuid& right) noexcept = default;
    [[nodiscard]] friend constexpr bool operator==(const uuid& left, const uuid& right) noexcept = default;

private:
    std::array<std::byte, byte_size> bytes_{};
};

namespace detail {
struct decimal_parse_access;
}  // namespace detail

// Exact base-10 fixed-point decimal (up to 28 significant digits, scale 0..28).
// Normalized on construction: canonical value comparison normalizes trailing
// fractional zeros (-0.00 == 0, 1.20 == 1.2) while preserving exact fractional
// digits up to 28 total digits.
class decimal final {
public:
    static constexpr std::uint8_t max_digits = 28;
    static constexpr std::size_t max_text_size = max_digits + 3U;

    constexpr decimal() noexcept = default;

    template <standard_integer integer_type>
    explicit constexpr decimal(integer_type integer) noexcept {
        if constexpr (std::is_signed_v<integer_type>) {
            if (integer < 0) {
                negative_ = true;
                const auto signed_value = static_cast<std::int64_t>(integer);
                lo_ = static_cast<std::uint64_t>(-(signed_value + 1)) + 1ULL;
                return;
            }
        }
        lo_ = static_cast<std::uint64_t>(integer);
    }

    explicit decimal(std::string_view text);

    template <standard_integer integer_type, standard_integer scale_type = int>
    [[nodiscard]] static constexpr std::optional<decimal> try_from_scaled(integer_type unscaled, scale_type scale = 0) noexcept {
        if (!std::in_range<std::int64_t>(unscaled) || std::cmp_less(scale, 0) || std::cmp_greater(scale, max_digits)) {
            return std::nullopt;
        }
        decimal result(unscaled);
        result.scale_ = static_cast<std::uint8_t>(scale);
        result.normalize_zero();
        return result;
    }

    template <standard_integer integer_type, standard_integer scale_type = int>
    [[nodiscard]] static constexpr decimal from_scaled(integer_type unscaled, scale_type scale = 0) {
        const auto result = try_from_scaled(unscaled, scale);
        if (!result) {
            throw std::out_of_range("decimal unscaled value or scale out of range");
        }
        return *result;
    }

    [[nodiscard]] static std::optional<decimal> try_parse(std::string_view text) noexcept;

private:
    friend struct detail::decimal_parse_access;

    [[nodiscard]] static std::optional<decimal> parse(std::string_view text, bool* out_of_range) noexcept;

public:
    [[nodiscard]] constexpr bool is_zero() const noexcept {
        return hi_ == 0 && lo_ == 0;
    }

    [[nodiscard]] constexpr bool is_negative() const noexcept {
        return negative_;
    }

    [[nodiscard]] constexpr std::uint8_t scale() const noexcept {
        return scale_;
    }

    [[nodiscard]] std::string_view format_to(std::span<char, max_text_size> output RUVIA_LIFETIMEBOUND) const noexcept;

    void append_to(std::string& output) const;
    [[nodiscard]] std::string to_string() const;

    [[nodiscard]] friend std::strong_ordering operator<=>(const decimal& left, const decimal& right) noexcept {
        return left.compare(right);
    }

    [[nodiscard]] friend bool operator==(const decimal& left, const decimal& right) noexcept {
        return left.compare(right) == std::strong_ordering::equal;
    }

private:
    [[nodiscard]] std::strong_ordering compare(const decimal& other) const noexcept;

    constexpr void normalize_zero() noexcept {
        if (hi_ == 0 && lo_ == 0) {
            negative_ = false;
        }
    }

    static constexpr void multiply_add_10(std::uint64_t& hi, std::uint64_t& lo, std::uint32_t add) noexcept {
        const std::uint64_t lo_low = (lo & 0xFFFFFFFFULL) * 10ULL + add;
        const std::uint64_t lo_high = (lo >> 32) * 10ULL + (lo_low >> 32);
        lo = (lo_high << 32) | (lo_low & 0xFFFFFFFFULL);
        hi = hi * 10ULL + (lo_high >> 32);
    }

    std::uint64_t hi_{0};
    std::uint64_t lo_{0};
    std::uint8_t scale_{0};
    bool negative_{false};
};

namespace detail {
struct decimal_parse_access final {
    struct limbs_type final {
        std::uint64_t hi_;
        std::uint64_t lo_;
    };

    [[nodiscard]] static std::optional<decimal> parse(std::string_view text, bool& out_of_range) noexcept {
        out_of_range = false;
        return decimal::parse(text, &out_of_range);
    }

    static constexpr void multiply_add_10(std::uint64_t& hi, std::uint64_t& lo, std::uint32_t add) noexcept {
        decimal::multiply_add_10(hi, lo, add);
    }

    [[nodiscard]] static constexpr limbs_type limbs(const decimal& value) noexcept {
        return {value.hi_, value.lo_};
    }

    [[nodiscard]] static constexpr decimal from_parts(std::uint64_t hi, std::uint64_t lo, std::uint8_t scale, bool negative) noexcept {
        decimal result;
        result.hi_ = hi;
        result.lo_ = lo;
        result.scale_ = scale;
        result.negative_ = negative;
        result.normalize_zero();
        return result;
    }
};
}  // namespace detail

// Enum string reflection (ADL-discovered, works inside any namespace).
template <typename enum_type>
struct enum_entry final {
    enum_type value_;
    std::string_view name_;
};

namespace detail {

template <typename enum_type, typename... entry_types>
[[nodiscard]] constexpr auto make_enum_entries(entry_types... entries) noexcept {
    static_assert(sizeof...(entry_types) > 0, "RUVIA_ENUM requires at least one RUVIA_ENUM_VALUE");
    return ::std::array<::ruvia::enum_entry<enum_type>, sizeof...(entry_types)>{entries...};
}

template <typename enum_type, std::size_t count>
[[nodiscard]] consteval bool validate_enum_entries(const ::std::array<::ruvia::enum_entry<enum_type>, count>& entries) noexcept {
    if (count == 0) {
        return false;
    }
    for (std::size_t i = 0; i < count; ++i) {
        if (entries[i].name_.empty() || !::ruvia::is_valid_utf8(entries[i].name_)) {
            return false;
        }
        for (std::size_t j = i + 1; j < count; ++j) {
            if (entries[i].name_ == entries[j].name_ || entries[i].value_ == entries[j].value_) {
                return false;
            }
        }
    }
    return true;
}

}  // namespace detail

#define RUVIA_ENUM_VALUE(enumerator, wire_name)                        \
    ::ruvia::enum_entry<::std::remove_cvref_t<decltype(enumerator)>> { \
        enumerator, wire_name                                          \
    }

#define RUVIA_ENUM(enum_type, ...)                                                              \
    [[nodiscard]] constexpr auto ruvia_enum_entries(::std::type_identity<enum_type>) noexcept { \
        return ::ruvia::detail::make_enum_entries<enum_type>(__VA_ARGS__);                      \
    }                                                                                           \
    static_assert(::ruvia::detail::validate_enum_entries<enum_type>(                            \
                      ruvia_enum_entries(::std::type_identity<enum_type>{})),                   \
        "RUVIA_ENUM wire names and enumerators must be non-empty, valid UTF-8, and unique")

template <typename t_type>
concept enum_model = std::is_enum_v<std::remove_cvref_t<t_type>> && requires {
    ruvia_enum_entries(std::type_identity<std::remove_cvref_t<t_type>>{});
};

namespace detail {

template <typename t_type>
inline constexpr bool is_ruvia_enum = enum_model<t_type>;

}  // namespace detail

template <enum_model enum_type>
[[nodiscard]] constexpr std::optional<std::remove_cvref_t<enum_type>> try_parse_enum(std::string_view text) noexcept {
    using clean_type = std::remove_cvref_t<enum_type>;
    constexpr auto entries = ruvia_enum_entries(std::type_identity<clean_type>{});
    for (const auto& entry : entries) {
        if (entry.name_ == text) {
            return entry.value_;
        }
    }
    return std::nullopt;
}

template <enum_model enum_type>
[[nodiscard]] constexpr std::optional<std::string_view> try_format_enum(enum_type value) noexcept {
    constexpr auto entries = ruvia_enum_entries(std::type_identity<std::remove_cvref_t<enum_type>>{});
    for (const auto& entry : entries) {
        if (entry.value_ == value) {
            return entry.name_;
        }
    }
    return std::nullopt;
}

namespace detail {

// Serializers treat an unmapped enumerator as a local program error.
template <typename enum_type>
    requires is_ruvia_enum<enum_type>
[[nodiscard]] constexpr std::string_view require_enum_name(enum_type value) {
    const auto formatted = try_format_enum(value);
    if (!formatted) {
        throw std::invalid_argument("unmapped RUVIA_ENUM value");
    }
    return *formatted;
}

[[nodiscard]] std::optional<bool> parse_request_bool(std::string_view decoded) noexcept;

void append_encoded_binary(std::string& output, byte_view value, bytes_encoding encoding = bytes_encoding::base64);
[[nodiscard]] std::size_t model_binary_token_size(std::size_t raw_size, bytes_encoding encoding);
void write_model_binary_token(std::span<char> token, byte_view value, bytes_encoding encoding) noexcept;
void append_model_binary(std::string& output, byte_view value, bytes_encoding encoding = bytes_encoding::base64);
[[nodiscard]] std::optional<std::vector<std::byte>> decode_model_binary(std::string_view encoded, bytes_encoding encoding = bytes_encoding::base64);

void format_model_civil_date(civil_date date, std::span<char, civil_date_wire_size> output);
void append_civil_date(std::string& out, civil_date ymd);

template <typename duration_type>
[[nodiscard]] std::optional<std::chrono::sys_time<duration_type>> try_parse_rfc3339(std::string_view text) noexcept {
    const auto parsed = parse_rfc3339_utc(text);
    // Model timestamps must be representable after conversion to UTC.
    if (!parsed || !try_rfc3339_microseconds(*parsed)) {
        return std::nullopt;
    }
    return std::chrono::floor<duration_type>(*parsed);
}

template <typename duration_type>
[[nodiscard]] inline std::string_view format_model_timestamp(std::chrono::sys_time<duration_type> tp, std::span<char, rfc3339_utc_max_size> buffer RUVIA_LIFETIMEBOUND) {
    using enum rfc3339_subsecond_precision;
    constexpr auto precision = std::same_as<duration_type, std::chrono::microseconds> ? microseconds : (std::same_as<duration_type, std::chrono::milliseconds> ? milliseconds : seconds);
    const auto formatted = format_rfc3339_utc_to(tp, buffer, precision);
    if (!formatted.has_value()) {
        throw std::invalid_argument("RFC 3339 timestamp must be in years 0000..9999");
    }
    return *formatted;
}

template <typename duration_type>
inline void append_rfc3339(std::string& out, std::chrono::sys_time<duration_type> tp) {
    std::array<char, rfc3339_utc_max_size> buffer;
    out.append(format_model_timestamp(tp, buffer));
}

template <typename t_type>
inline constexpr bool is_chrono_timestamp = std::is_same_v<std::remove_cvref_t<t_type>, utc_seconds> ||
    std::is_same_v<std::remove_cvref_t<t_type>, utc_milliseconds> ||
    std::is_same_v<std::remove_cvref_t<t_type>, utc_microseconds>;

// Implicit timestamp conversions only refine precision; the count is compared
// in the source precision so scaling it to the target cannot overflow.
template <typename target_type, typename source_type>
    requires(is_chrono_timestamp<target_type> && is_chrono_timestamp<source_type>)
[[nodiscard]] constexpr bool timestamp_fits(source_type value) noexcept {
    using factor = std::ratio_divide<typename source_type::period, typename target_type::period>;
    if constexpr (factor::num > 1) {
        const auto count = value.time_since_epoch().count();
        return std::cmp_less_equal(count, (target_type::duration::max)().count() / factor::num) &&
            std::cmp_greater_equal(count, (target_type::duration::min)().count() / factor::num);
    } else {
        return true;
    }
}

// Intercept conversions before a container's element parameter (including
// optional<T>) can narrow a number or overflow a duration conversion.
template <typename target_type, typename source_type>
concept checked_model_conversion = !std::same_as<target_type, std::remove_cvref_t<source_type>> &&
    ((is_model_integer<target_type> && (is_model_integer<source_type> || std::floating_point<std::remove_cvref_t<source_type>>)) ||
        (is_model_floating<target_type> && std::floating_point<std::remove_cvref_t<source_type>>) ||
        (is_chrono_timestamp<target_type> && is_chrono_timestamp<source_type> && std::convertible_to<source_type, target_type>));

template <typename target_type, typename source_type>
concept checked_optional_conversion = is_optional_v<target_type> &&
    (checked_model_conversion<typename target_type::value_type, source_type> ||
        (is_optional_v<source_type> && checked_model_conversion<typename target_type::value_type, typename std::remove_cvref_t<source_type>::value_type>));

template <typename value_type, typename... argument_types>
    requires safe_model_arguments<value_type, argument_types&&...>
[[nodiscard]] value_type make_model_value(argument_types&&... arguments) {
    if constexpr (sizeof...(argument_types) == 1 && (std::same_as<std::remove_cvref_t<argument_types>, value_type> && ...)) {
        return clone_model_value(std::forward<argument_types>(arguments)...);
    } else if constexpr (sizeof...(argument_types) == 0 && std::default_initializable<value_type>) {
        return value_type();
    } else if constexpr (sizeof...(argument_types) == 1 && std::same_as<value_type, bool> &&
        ((std::same_as<std::remove_cvref_t<argument_types>, std::vector<bool>::reference> ||
             std::same_as<std::remove_cvref_t<argument_types>, std::vector<bool>::const_reference>) &&
            ...)) {
        return (static_cast<bool>(arguments), ...);
    } else if constexpr (sizeof...(argument_types) == 1 && is_model_integer<value_type> && (std::floating_point<std::remove_cvref_t<argument_types>> && ...)) {
        const auto input = (arguments, ...);
        // The exclusive upper bound is exact even when converting INT64_MAX
        // or UINT64_MAX to the source precision would round it up.
        const auto limit = std::ldexp(1.0, std::numeric_limits<value_type>::digits);
        if (!(input >= (std::is_signed_v<value_type> ? -limit : 0) && input < limit) || std::trunc(input) != input) {
            throw std::out_of_range("model integer value is out of range");
        }
        return static_cast<value_type>(input);
    } else if constexpr (sizeof...(argument_types) == 1 && is_model_scalar<value_type>) {
        return checked_model_scalar<value_type>(std::forward<argument_types>(arguments)...);
    } else if constexpr (sizeof...(argument_types) == 1 && is_chrono_timestamp<value_type> && (is_chrono_timestamp<argument_types> && ...)) {
        if (!timestamp_fits<value_type>(arguments...)) {
            throw std::out_of_range("timestamp value is out of range for target model field");
        }
        return value_type(arguments...);
    } else if constexpr (sizeof...(argument_types) == 1 && (checked_optional_conversion<value_type, argument_types> && ...)) {
        using inner_type = typename value_type::value_type;
        if constexpr ((is_optional_v<argument_types> && ...)) {
            if (!(arguments.has_value() && ...)) {
                return std::nullopt;
            }
            return make_model_value<inner_type>(*arguments...);
        } else {
            return make_model_value<inner_type>(arguments...);
        }
    } else {
        return value_type(std::forward<argument_types>(arguments)...);
    }
}

template <typename value_type, typename source_type>
    requires(is_optional_v<value_type> && checked_model_conversion<typename value_type::value_type, source_type>)
[[nodiscard]] value_type make_model_value(std::in_place_t, source_type&& source) {
    return make_model_value<typename value_type::value_type>(source);
}

template <typename t_type>
inline constexpr bool is_civil_date = std::is_same_v<std::remove_cvref_t<t_type>, civil_date>;

template <typename t_type>
inline constexpr bool is_ruvia_string = std::is_same_v<std::remove_cvref_t<t_type>, std::string>;

template <typename t_type>
inline constexpr bool is_model_text = is_ruvia_string<t_type> || std::same_as<std::remove_cvref_t<t_type>, model_string_view>;

// A read-only span can also expose string_view elements, not standalone fields.
template <typename t_type>
inline constexpr bool is_model_output_text = is_model_text<t_type> || std::same_as<std::remove_cvref_t<t_type>, std::string_view>;

template <typename t_type>
inline constexpr bool is_ruvia_bytes = std::is_same_v<std::remove_cvref_t<t_type>, std::vector<std::byte>>;

template <typename t_type>
inline constexpr bool is_ruvia_uuid = std::is_same_v<std::remove_cvref_t<t_type>, uuid>;

template <typename t_type>
inline constexpr bool is_ruvia_decimal = std::is_same_v<std::remove_cvref_t<t_type>, decimal>;

// Moving a leaf cannot move a containing model. Its address can still be
// the source of an insertion back into its own container.
template <typename t_type>
inline constexpr bool nothrow_model_move_leaf = std::is_scalar_v<t_type> || is_model_text<t_type> || is_model_output_view<t_type> || is_ruvia_bytes<t_type> ||
    is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type> || std::same_as<t_type, uuid> || std::same_as<t_type, decimal> || is_chrono_timestamp<t_type> || is_civil_date<t_type>;

// Transitive properties of the declared value graph, computed once per schema.
enum class model_property { json_token,
    json_only,
    output_view,
    output_only,
    required_fields,
    defaults,
    rules };

template <model_property kind, typename value_type, typename... ancestors>
inline constexpr bool contains_model_property = [] {
    if constexpr (kind == model_property::json_token || kind == model_property::json_only) {
        return is_ruvia_json_value<value_type> || is_ruvia_json_object<value_type>;
    } else if constexpr (kind == model_property::output_view) {
        return std::same_as<value_type, model_string_view> || is_model_output_view<value_type>;
    } else if constexpr (kind == model_property::output_only) {
        return is_model_output_only<value_type>;
    } else if constexpr (is_model_span<value_type>) {
        return contains_model_property<kind, typename value_type::value_type, ancestors...>;
    } else {
        return false;
    }
}();

template <model_property kind, typename value_type, typename... ancestors>
inline constexpr bool contains_model_property<kind, std::optional<value_type>, ancestors...> = kind == model_property::json_only || contains_model_property<kind, value_type, ancestors...>;

template <typename value_type>
inline constexpr bool contains_dynamic_json = contains_model_property<model_property::json_token, value_type>;

template <typename value_type, typename arg_type>
inline constexpr bool adopts_model_argument = std::same_as<value_type, arg_type>;

template <typename inner_type, typename arg_type>
inline constexpr bool adopts_model_argument<std::optional<inner_type>, arg_type> =
    std::same_as<std::optional<inner_type>, arg_type> || adopts_model_argument<inner_type, arg_type>;

template <typename collection_type>
inline constexpr std::size_t model_collection_item_bytes = [] {
    using item_type = typename collection_type::value_type;
    return is_ruvia_map<collection_type> ? 2 * sizeof(item_type) : 4 * (sizeof(item_type) + sizeof(item_type*));
}();

// A parser owns the new element and has already checked key uniqueness.
struct model_value_factory final {
    template <typename target_type>
    static void emplace_parsed(target_type& target, typename target_type::value_type&& value) {
        target.emplace_parsed(std::move(value));
    }

    template <typename map_type>
    [[nodiscard]] static auto prepare_map_key(const map_type& target, std::string_view key) noexcept {
        return target.locate_key(key);
    }

    template <typename map_type>
    static auto& emplace_parsed_map_new(map_type& target, std::string_view key, typename map_type::mapped_type&& value, typename map_type::key_position position) {
        return target.append_unique(key, std::move(value), position);
    }
};

template <typename t_type>
inline constexpr bool model_field_value = is_model_text<t_type> || is_ruvia_bytes<t_type> || is_model_scalar<t_type> || is_ruvia_enum<t_type> || is_ruvia_uuid<t_type> || is_ruvia_decimal<t_type> || is_chrono_timestamp<t_type> || is_civil_date<t_type> || is_ruvia_json_value<t_type> || is_ruvia_json_object<t_type> || is_model<t_type> || is_tagged_variant<t_type> || model_output_traits<t_type>::value;

template <typename element_type, std::size_t extent>
inline constexpr bool model_field_value<std::span<const element_type, extent>> = !std::is_volatile_v<element_type> &&
    (model_field_value<element_type> || std::same_as<element_type, std::string_view>);

template <typename t_type>
inline constexpr bool is_model_field = model_field_value<std::remove_cvref_t<t_type>>;

[[noreturn]] void throw_model_move_source_owns_destination();

struct model_move_guard final {
    template <typename t_type>
    static constexpr bool can_own = is_optional_v<t_type> || requires(const t_type& value, const void* address) { value.owns_model_address(address); };

    template <typename t_type>
    [[nodiscard]] static bool owns(const t_type& value, const void* address) noexcept {
        if constexpr (is_optional_v<t_type>) {
            return value && owns(*value, address);
        } else if constexpr (can_own<t_type>) {
            return value.owns_model_address(address);
        } else {
            return false;
        }
    }

    template <typename t_type>
    [[nodiscard]] static bool owns(const std::vector<t_type>& items, const void* address) noexcept {
        if constexpr (!nothrow_model_move_leaf<t_type>) {
            if (address_within_range(address, items.data(), items.size() * sizeof(t_type))) {
                return true;
            }
            if constexpr (can_own<t_type>) {
                for (const auto& item : items) {
                    if (owns(item, address)) {
                        return true;
                    }
                }
            }
        }
        return false;
    }

    template <typename t_type>
    static void reject_owned(const t_type& source, const void* destination) {
        if (owns(source, destination)) {
            throw_model_move_source_owns_destination();
        }
    }
};

// Pass the borrow through emplace_back/make_unique, not the aliased element
// as an rvalue. Only construction in the allocated slot consumes the source.
template <typename value_type, typename source_type>
struct pending_element_move final {
    source_type& source_;

    operator value_type() && noexcept(std::is_nothrow_constructible_v<value_type, source_type&&>) {
        return value_type(std::move(source_));
    }
};

template <typename value_type, typename container_type, typename source_type>
    requires(!std::is_lvalue_reference_v<source_type> && !std::is_const_v<source_type> && !std::is_scalar_v<source_type> &&
        adopts_model_argument<value_type, source_type>)
[[nodiscard]] pending_element_move<value_type, source_type> prepare_model_element(container_type& container, source_type&& source) {
    if constexpr (!nothrow_model_move_leaf<value_type> && !nothrow_model_move_leaf<source_type>) {
        const auto* destination = std::addressof(container);
        if (address_within_range(destination, std::addressof(source), sizeof(source_type)) || model_move_guard::owns(source, destination)) {
            throw_model_move_source_owns_destination();
        }
    }
    return {source};
}

// Constructing an optional in place can transfer the same tree as passing
// its contained value directly. Check ownership before either conversion.
template <typename value_type, typename container_type, typename source_type>
    requires(is_optional_v<value_type> && adopts_model_argument<typename value_type::value_type, source_type> && !std::is_scalar_v<source_type>)
[[nodiscard]] auto prepare_model_element(container_type& container, std::in_place_t, source_type&& source) {
    return prepare_model_element<value_type>(container, std::move(source));
}

template <typename value_type, typename container_type, typename... args_type>
[[nodiscard]] value_type prepare_model_element(container_type&, args_type&&... args) {
    return make_model_value<value_type>(std::forward<args_type>(args)...);
}

}  // namespace detail

template <typename t_type>
concept model_field_type = detail::is_model_field<t_type>;

template <typename t_type>
concept model_input_field = model_field_type<t_type> && !detail::contains_model_property<detail::model_property::output_only, std::remove_cvref_t<t_type>>;

}  // namespace ruvia
