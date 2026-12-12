#pragma once

#include <algorithm>
#include <array>
#include <chrono>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <memory>
#include <optional>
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

// Model value types shared by RUVIA_MODEL, SQL entities and Redis entities.
// Pure Sans-I/O owning values: native C++ scalars (bool, int8_t..int64_t,
// uint8_t..uint64_t, float, double), ruvia::string, ruvia::bytes (std::byte),
// ruvia::uuid (RFC 9562), ruvia::decimal, std::chrono time/date aliases,
// RUVIA_ENUM, ruvia::array, ruvia::boxed_array, and ruvia::map.

namespace ruvia {

class bytes;
class string;
template <typename t_type>
class array;
template <typename t_type>
class boxed_array;
template <typename v_type>
class map;

enum class bytes_encoding : std::uint8_t {
    base64,
    base64url,
    hex,
};

using utc_seconds = std::chrono::sys_seconds;
using utc_milliseconds = std::chrono::sys_time<std::chrono::milliseconds>;
using utc_microseconds = std::chrono::sys_time<std::chrono::microseconds>;
using civil_date = std::chrono::year_month_day;

}  // namespace ruvia

namespace ruvia::detail {

template <typename t_type>
inline constexpr bool is_model_integer = standard_integer<std::remove_cvref_t<t_type>>;

template <typename t_type>
inline constexpr bool is_model_floating = std::is_same_v<std::remove_cvref_t<t_type>, float> || std::is_same_v<std::remove_cvref_t<t_type>, double>;

template <typename t_type>
inline constexpr bool is_model_scalar = std::is_same_v<std::remove_cvref_t<t_type>, bool> || is_model_integer<t_type> || is_model_floating<t_type>;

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
        return static_cast<target_type>(checked_input);
#else
        return static_cast<target_type>(input);
#endif
    } else {
        return static_cast<target_type>(input);
    }
}

struct model_value_factory;

[[nodiscard]] std::uint64_t hash_map_key(std::string_view key) noexcept;

// Specialized by the dynamic JSON codec for aggregate types with borrowable leaves.
template <typename value_type>
struct model_text_retention {};

template <typename value_type>
void retain_model_text(value_type& value) {
    if constexpr (requires { model_text_retention<value_type>::own(value); }) {
        model_text_retention<value_type>::own(value);
    }
}

template <typename t_type>
[[nodiscard]] std::remove_cvref_t<t_type> clone_model_value(t_type&& value) {
    using value_type = std::remove_cvref_t<t_type>;
    if constexpr (std::is_lvalue_reference_v<t_type&&> || std::is_const_v<std::remove_reference_t<t_type>>) {
        if constexpr (requires(const value_type& source) { source.clone(); }) {
            return value.clone();
        } else {
            return value;
        }
    } else if constexpr (requires(value_type&& source) { std::move(source).take_owned(); }) {
        return std::move(value).take_owned();
    } else {
        retain_model_text(value);
        return std::move(value);
    }
}

template <typename value_type, typename... argument_types>
[[nodiscard]] value_type make_model_value(argument_types&&... arguments) {
    if constexpr (sizeof...(argument_types) == 1 && (std::same_as<std::remove_cvref_t<argument_types>, value_type> && ...)) {
        return clone_model_value(std::forward<argument_types>(arguments)...);
    } else if constexpr (sizeof...(argument_types) == 0 && std::default_initializable<value_type>) {
        return value_type();
    } else if constexpr (sizeof...(argument_types) == 1 && is_model_integer<value_type>) {
        static_assert((is_model_integer<argument_types> && ...), "integer model elements require a standard integer value");
        return checked_model_integer<value_type>(std::forward<argument_types>(arguments)...);
    } else if constexpr (sizeof...(argument_types) == 1 && is_model_floating<value_type>) {
        if constexpr ((std::floating_point<std::remove_cvref_t<argument_types>> && ...)) {
            return checked_model_float<value_type>(std::forward<argument_types>(arguments)...);
        } else if constexpr ((is_model_integer<argument_types> && ...)) {
            return (static_cast<value_type>(std::forward<argument_types>(arguments)), ...);
        } else {
            static_assert((is_model_integer<argument_types> && ...), "floating-point model elements require a floating-point or standard integer value");
        }
    } else if constexpr (sizeof...(argument_types) == 1 && std::same_as<value_type, bool>) {
        static_assert(((std::same_as<std::remove_cvref_t<argument_types>, bool> ||
                           std::same_as<std::remove_cvref_t<argument_types>, std::vector<bool>::reference> ||
                           std::same_as<std::remove_cvref_t<argument_types>, std::vector<bool>::const_reference>) &&
                          ...),
            "bool model elements require a bool value");
        return value_type(std::forward<argument_types>(arguments)...);
    } else {
        return value_type(std::forward<argument_types>(arguments)...);
    }
}

}  // namespace ruvia::detail

namespace ruvia {

class string final {
public:
    string() noexcept = default;

    string(std::string_view value);
    string(const char* value);

    template <std::same_as<std::string> string_type>
    string(string_type&& value) noexcept :
        value_(std::move(value)) {}

    string(const string&) = delete;
    string& operator=(const string&) = delete;

    string(string&& other) noexcept;
    string& operator=(string&& other) noexcept;

    [[nodiscard]] string clone() const;

    [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    [[nodiscard]] std::string_view view() const&& = delete;

    [[nodiscard]] const char* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return value_.data();
    }
    [[nodiscard]] const char* data() const&& = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return value_.size();
    }

    [[nodiscard]] bool empty() const noexcept {
        return value_.empty();
    }

    operator std::string_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return view();
    }
    operator std::string_view() const&& = delete;

    friend bool operator==(const string& left, const string& right) noexcept {
        return left.value_ == right.value_;
    }

    friend bool operator==(const string& left, std::string_view right) noexcept {
        return left.value_ == right;
    }

    void assign(std::string_view value) &;
    void assign(std::string_view) && = delete;

    template <std::same_as<std::string> string_type>
    void assign(string_type&& value) & noexcept {
        value_ = std::move(value);
    }
    template <std::same_as<std::string> string_type>
    void assign(string_type&&) && = delete;

    [[nodiscard]] std::string take_string() && noexcept;
    std::string take_string() & = delete;

private:
    std::string value_;
};

class bytes final {
public:
    bytes() noexcept = default;

    bytes(byte_view value);

    template <std::same_as<std::vector<std::byte>> vector_type>
    bytes(vector_type&& value) noexcept :
        items_(std::move(value)) {}

    bytes(const bytes&) = delete;
    bytes& operator=(const bytes&) = delete;

    bytes(bytes&& other) noexcept;
    bytes& operator=(bytes&& other) noexcept;

    [[nodiscard]] bytes clone() const;

    [[nodiscard]] byte_view view() const& noexcept RUVIA_LIFETIMEBOUND {
        return byte_view(items_);
    }
    byte_view view() const&& = delete;

    [[nodiscard]] const std::byte* data() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.data();
    }
    const std::byte* data() const&& = delete;

    operator byte_view() const& noexcept RUVIA_LIFETIMEBOUND {
        return view();
    }
    operator byte_view() const&& = delete;

    [[nodiscard]] std::size_t size() const noexcept {
        return items_.size();
    }
    [[nodiscard]] bool empty() const noexcept {
        return items_.empty();
    }
    [[nodiscard]] std::byte operator[](std::size_t index) const noexcept {
        return items_[index];
    }

    void assign(byte_view value) &;
    void assign(byte_view) && = delete;

    template <std::same_as<std::vector<std::byte>> vector_type>
    void assign(vector_type&& value) & noexcept {
        items_ = std::move(value);
    }
    template <std::same_as<std::vector<std::byte>> vector_type>
    void assign(vector_type&&) && = delete;

    [[nodiscard]] std::vector<std::byte> take_bytes() && noexcept;
    std::vector<std::byte> take_bytes() & = delete;

    friend bool operator==(const bytes& left, const bytes& right) noexcept {
        return left.equals(right.view());
    }

    friend bool operator==(const bytes& left, byte_view right) noexcept {
        return left.equals(right);
    }

private:
    [[nodiscard]] bool equals(byte_view other) const noexcept;

    std::vector<std::byte> items_;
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

    [[nodiscard]] static constexpr std::optional<decimal> try_parse(std::string_view text) noexcept {
        return parse(text, nullptr);
    }

private:
    friend struct detail::decimal_parse_access;

    [[nodiscard]] static constexpr std::optional<decimal> parse(std::string_view text, bool* out_of_range) noexcept {
        if (text.empty()) {
            return std::nullopt;
        }
        std::size_t index = 0;
        bool negative = false;
        if (text[index] == '-') {
            negative = true;
            ++index;
        } else if (text[index] == '+') {
            return std::nullopt;
        }
        if (index >= text.size()) {
            return std::nullopt;
        }
        std::uint64_t hi = 0;
        std::uint64_t lo = 0;
        std::size_t int_digits = 0;
        std::size_t frac_digits = 0;
        std::size_t significant_digits = 0;
        bool in_fraction = false;

        for (; index < text.size(); ++index) {
            const char ch = text[index];
            if (ch == '.') {
                if (in_fraction || int_digits == 0) {
                    return std::nullopt;
                }
                in_fraction = true;
                continue;
            }
            if (ch < '0' || ch > '9') {
                return std::nullopt;
            }
            const auto digit = static_cast<std::uint32_t>(ch - '0');
            if (in_fraction) {
                ++frac_digits;
            } else {
                ++int_digits;
            }
            if (hi != 0 || lo != 0 || digit != 0 || in_fraction) {
                // Leading fractional zeros after 0. still consume scale.
                ++significant_digits;
            }
            if (frac_digits > max_digits || significant_digits > max_digits) {
                if (out_of_range == nullptr) {
                    return std::nullopt;
                }
                // Finish checking the syntax before reporting a range error.
                continue;
            }
            multiply_add_10(hi, lo, digit);
        }
        if (int_digits == 0 || (in_fraction && frac_digits == 0)) {
            return std::nullopt;
        }
        if (frac_digits > max_digits || significant_digits > max_digits) {
            *out_of_range = true;
            return std::nullopt;
        }
        decimal result;
        result.hi_ = hi;
        result.lo_ = lo;
        result.scale_ = static_cast<std::uint8_t>(frac_digits);
        result.negative_ = negative;
        result.normalize_zero();
        return result;
    }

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

    [[nodiscard]] constexpr std::string_view format_to(std::span<char, max_text_size> output RUVIA_LIFETIMEBOUND) const noexcept {
        std::array<char, max_text_size> scratch{};
        std::size_t pos = max_text_size;
        auto hi = hi_;
        auto lo = lo_;
        if (scale_ != 0) {
            auto remaining = scale_;
            while (remaining != 0 && (hi != 0 || lo != 0)) {
                scratch[--pos] = static_cast<char>('0' + divide_10(hi, lo));
                --remaining;
            }
            while (remaining != 0) {
                scratch[--pos] = '0';
                --remaining;
            }
            scratch[--pos] = '.';
        }
        do {
            scratch[--pos] = static_cast<char>('0' + divide_10(hi, lo));
        } while (hi != 0 || lo != 0);
        if (negative_) {
            scratch[--pos] = '-';
        }
        const std::size_t count = max_text_size - pos;
        for (std::size_t i = 0; i < count; ++i) {
            output[i] = scratch[pos + i];
        }
        return std::string_view(output.data(), count);
    }

    void append_to(std::string& output) const;
    [[nodiscard]] std::string to_string() const;

    [[nodiscard]] friend constexpr std::strong_ordering operator<=>(const decimal& left, const decimal& right) noexcept {
        if (left.negative_ != right.negative_) {
            return left.negative_ ? std::strong_ordering::less : std::strong_ordering::greater;
        }
        auto l_hi = left.hi_;
        auto l_lo = left.lo_;
        auto l_scale = left.scale_;
        auto r_hi = right.hi_;
        auto r_lo = right.lo_;
        auto r_scale = right.scale_;
        strip_trailing_zeros(l_hi, l_lo, l_scale);
        strip_trailing_zeros(r_hi, r_lo, r_scale);
        while (l_scale < r_scale) {
            if (!try_multiply_10(l_hi, l_lo)) {
                return left.negative_ ? std::strong_ordering::less : std::strong_ordering::greater;
            }
            ++l_scale;
        }
        while (r_scale < l_scale) {
            if (!try_multiply_10(r_hi, r_lo)) {
                return left.negative_ ? std::strong_ordering::greater : std::strong_ordering::less;
            }
            ++r_scale;
        }
        const auto mag = l_hi != r_hi ? (l_hi <=> r_hi) : (l_lo <=> r_lo);
        if (mag == std::strong_ordering::equal) {
            return std::strong_ordering::equal;
        }
        return left.negative_ ? (0 <=> mag) : mag;
    }

    [[nodiscard]] friend constexpr bool operator==(const decimal& left, const decimal& right) noexcept {
        return (left <=> right) == std::strong_ordering::equal;
    }

private:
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

    [[nodiscard]] static constexpr bool try_multiply_10(std::uint64_t& hi, std::uint64_t& lo) noexcept {
        constexpr std::uint64_t max_u64 = (std::numeric_limits<std::uint64_t>::max)();
        const std::uint64_t lo_low = (lo & 0xFFFFFFFFULL) * 10ULL;
        const std::uint64_t lo_high = (lo >> 32) * 10ULL + (lo_low >> 32);
        const std::uint64_t carry = lo_high >> 32;
        if (hi > (max_u64 - carry) / 10ULL) {
            return false;
        }
        lo = (lo_high << 32) | (lo_low & 0xFFFFFFFFULL);
        hi = hi * 10ULL + carry;
        return true;
    }

    [[nodiscard]] static constexpr std::uint32_t divide_10(std::uint64_t& hi, std::uint64_t& lo) noexcept {
        const std::uint64_t rem_hi = hi % 10ULL;
        hi /= 10ULL;
        const std::uint64_t mid = (rem_hi << 32) | (lo >> 32);
        const std::uint64_t q_mid = mid / 10ULL;
        const std::uint64_t rem_mid = mid % 10ULL;
        const std::uint64_t low = (rem_mid << 32) | (lo & 0xFFFFFFFFULL);
        const std::uint64_t q_low = low / 10ULL;
        const auto rem = static_cast<std::uint32_t>(low % 10ULL);
        lo = (q_mid << 32) | q_low;
        return rem;
    }

    static constexpr void strip_trailing_zeros(std::uint64_t& hi, std::uint64_t& lo, std::uint8_t& scale) noexcept {
        if (hi == 0 && lo == 0) {
            scale = 0;
            return;
        }
        while (scale > 0) {
            auto candidate_hi = hi;
            auto candidate_lo = lo;
            if (divide_10(candidate_hi, candidate_lo) != 0) {
                break;
            }
            hi = candidate_hi;
            lo = candidate_lo;
            --scale;
        }
    }

    std::uint64_t hi_{0};
    std::uint64_t lo_{0};
    std::uint8_t scale_{0};
    bool negative_{false};
};

namespace detail {
struct decimal_parse_access final {
    [[nodiscard]] static constexpr std::optional<decimal> parse(std::string_view text, bool& out_of_range) noexcept {
        out_of_range = false;
        return decimal::parse(text, &out_of_range);
    }

    static constexpr void multiply_add_10(std::uint64_t& hi, std::uint64_t& lo, std::uint32_t add) noexcept {
        decimal::multiply_add_10(hi, lo, add);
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

void append_model_binary(std::string& output, byte_view value, bytes_encoding encoding = bytes_encoding::base64);
[[nodiscard]] std::optional<bytes> decode_model_binary(std::string_view encoded, bytes_encoding encoding = bytes_encoding::base64);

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

template <typename t_type>
inline constexpr bool is_civil_date = std::is_same_v<std::remove_cvref_t<t_type>, civil_date>;

// Leaf types whose move-assignment cannot throw (excludes dynamic JSON types
// that may retain borrowed text on replacement).
template <typename t_type>
inline constexpr bool nothrow_model_move_leaf = std::is_scalar_v<t_type> || std::same_as<t_type, string> || std::same_as<t_type, bytes> ||
    std::same_as<t_type, uuid> || std::same_as<t_type, decimal> || is_chrono_timestamp<t_type> || is_civil_date<t_type>;

// Moving a leaf cannot move a containing model. Its address can still be
// the source of an insertion back into its own container.
template <typename t_type>
inline constexpr bool model_move_leaf = nothrow_model_move_leaf<t_type>;

// Specialized by json_value.h and model_schema.h for types that can hold
// borrowed dynamic JSON tokens.
template <typename value_type, typename... ancestors>
inline constexpr bool contains_borrowable_json = false;

template <typename value_type, typename... ancestors>
inline constexpr bool contains_borrowable_json<array<value_type>, ancestors...> = contains_borrowable_json<value_type, ancestors...>;
template <typename value_type, typename... ancestors>
inline constexpr bool contains_borrowable_json<boxed_array<value_type>, ancestors...> = contains_borrowable_json<value_type, ancestors...>;
template <typename value_type, typename... ancestors>
inline constexpr bool contains_borrowable_json<map<value_type>, ancestors...> = contains_borrowable_json<value_type, ancestors...>;

template <typename value_type, typename arg_type>
inline constexpr bool adopts_model_argument = std::same_as<value_type, arg_type>;

[[noreturn]] void throw_model_move_source_owns_destination();

struct model_move_guard final {
    template <typename t_type>
    static constexpr bool can_own = requires(const t_type& value, const void* address) { value.owns_model_address(address); };

    template <typename t_type>
    [[nodiscard]] static bool owns(const t_type& value, const void* address) noexcept {
        if constexpr (can_own<t_type>) {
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

    template <typename source_type, typename container_type>
    static void prepare_replacement(source_type& source, const container_type& destination) {
        reject_owned(source, std::addressof(destination));
        if constexpr (requires { model_text_retention<source_type>::own(source); }) {
            if (!destination.empty()) {
                retain_model_text(source);
            }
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
        (adopts_model_argument<value_type, source_type> ||
            (std::same_as<value_type, string> && std::same_as<source_type, std::string>) ||
            (std::same_as<value_type, bytes> && std::same_as<source_type, std::vector<std::byte>>)))
[[nodiscard]] pending_element_move<value_type, source_type> prepare_model_element(container_type& container, source_type&& source) {
    if constexpr (!model_move_leaf<value_type> && !model_move_leaf<source_type>) {
        const auto* destination = std::addressof(container);
        if (address_within_range(destination, std::addressof(source), sizeof(source_type)) || model_move_guard::owns(source, destination)) {
            throw_model_move_source_owns_destination();
        }
    }
    if constexpr (contains_borrowable_json<value_type>) {
        // A sibling may borrow inline text or a decoded key released by the move.
        if (model_move_guard::owns(container, std::addressof(source))) {
            retain_model_text(container);
        } else {
            retain_model_text(source);
        }
    }
    return {source};
}

template <typename value_type, typename container_type, typename... args_type>
[[nodiscard]] value_type prepare_model_element(container_type&, args_type&&... args) {
    return make_model_value<value_type>(std::forward<args_type>(args)...);
}

template <typename sequence_type>
void retain_model_prefix(sequence_type& values, std::size_t count) {
    if constexpr (contains_borrowable_json<sequence_type>) {
        model_text_retention<sequence_type>::own_prefix(values, count);
    }
}

}  // namespace detail

template <typename t_type>
class array final {
    static constexpr bool nothrow_move_assign = detail::nothrow_model_move_leaf<t_type>;

public:
    using value_type = t_type;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = t_type&;
    using const_reference = const t_type&;
    using iterator = typename std::vector<t_type>::iterator;
    using const_iterator = typename std::vector<t_type>::const_iterator;

    array() noexcept = default;

    template <std::same_as<std::vector<t_type>> vector_type>
    explicit array(vector_type&& items) noexcept :
        items_(std::move(items)) {}

    array(const array&) = delete;
    array& operator=(const array&) = delete;

    array(array&& other) noexcept :
        items_(std::move(other.items_)) {
        other.items_.clear();
    }

    array& operator=(array&& other) noexcept(nothrow_move_assign) {
        if (this != &other) {
            assign(std::move(other.items_));
        }
        return *this;
    }

    ~array() = default;

    [[nodiscard]] array clone() const {
        array copy;
        copy.reserve(size());
        for (const auto& value : items_) {
            copy.items_.emplace_back(detail::clone_model_value(value));
        }
        return copy;
    }

    [[nodiscard]] bool empty() const noexcept {
        return items_.empty();
    }

    [[nodiscard]] size_type size() const noexcept {
        return items_.size();
    }

    [[nodiscard]] size_type capacity() const noexcept {
        return items_.capacity();
    }

    [[nodiscard]] reference operator[](size_type index) & noexcept RUVIA_LIFETIMEBOUND {
        return items_[index];
    }
    [[nodiscard]] const_reference operator[](size_type index) const& noexcept RUVIA_LIFETIMEBOUND {
        return items_[index];
    }
    [[nodiscard]] const_reference operator[](size_type) const&& = delete;

    [[nodiscard]] reference front() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.front();
    }
    [[nodiscard]] const_reference front() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.front();
    }
    [[nodiscard]] const_reference front() const&& = delete;

    [[nodiscard]] reference back() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.back();
    }
    [[nodiscard]] const_reference back() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.back();
    }
    [[nodiscard]] const_reference back() const&& = delete;

    [[nodiscard]] iterator begin() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.begin();
    }
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.begin();
    }
    iterator begin() const&& = delete;

    [[nodiscard]] iterator end() & noexcept RUVIA_LIFETIMEBOUND {
        return items_.end();
    }
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_.end();
    }
    iterator end() const&& = delete;

    void reserve(size_type count) & {
        if (count > capacity()) {
            retain_before_relocation();
            items_.reserve(count);
        }
    }
    void reserve(size_type) && = delete;

    void clear() & noexcept {
        items_.clear();
    }
    void clear() && = delete;

    void resize(size_type count) & {
        if (count < size()) {
            truncate(count);
            return;
        }
        if (count > capacity()) {
            retain_before_relocation();
        }
        items_.resize(count);
    }
    void resize(size_type) && = delete;

    void resize(size_type count, const t_type& value) & {
        const auto old_size = size();
        if (count <= old_size) {
            if (count < old_size) {
                truncate(count);
            }
            return;
        }
        t_type stable = detail::clone_model_value(value);
        reserve(count);
        try {
            while (size() < count - 1) {
                items_.emplace_back(detail::clone_model_value(std::as_const(stable)));
            }
            items_.emplace_back(std::move(stable));
        } catch (...) {
            while (size() > old_size) {
                items_.pop_back();
            }
            throw;
        }
    }
    void resize(size_type, const t_type&) && = delete;

    [[nodiscard]] std::span<const t_type> items() const& noexcept RUVIA_LIFETIMEBOUND {
        return items_;
    }
    std::span<const t_type> items() const&& = delete;

    template <std::same_as<std::vector<t_type>> vector_type>
    void assign(vector_type&& value) & noexcept(nothrow_move_assign) {
        detail::model_move_guard::prepare_replacement(value, *this);
        auto moved = std::exchange(value, {});
        items_ = std::move(moved);
    }
    template <std::same_as<std::vector<t_type>> vector_type>
    void assign(vector_type&&) && = delete;

    [[nodiscard]] std::vector<t_type> take_items() && noexcept {
        return std::exchange(items_, {});
    }
    std::vector<t_type> take_items() & = delete;

    template <typename... args_type>
    reference emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        auto prepared = detail::prepare_model_element<t_type>(*this, std::forward<args_type>(args)...);
        if (size() == capacity()) {
            retain_before_relocation();
        }
        return items_.emplace_back(std::move(prepared));
    }
    template <typename... args_type>
    reference emplace_back(args_type&&...) && = delete;

    void push_back(const t_type& value) & {
        (void)emplace_back(value);
    }
    void push_back(const t_type&) && = delete;

    void push_back(t_type&& value) & {
        (void)emplace_back(std::move(value));
    }
    void push_back(t_type&&) && = delete;

    friend bool operator==(const array& left, const array& right) {
        return left.size() == right.size() && std::equal(left.begin(), left.end(), right.begin());
    }

private:
    friend struct detail::model_value_factory;
    friend struct detail::model_move_guard;

    void truncate(size_type count) {
        detail::retain_model_prefix(*this, count);
        while (size() > count) {
            items_.pop_back();
        }
    }

    void retain_before_relocation() {
        // JSON leaf documents live outside the vector; a model's short text does not.
        if constexpr (!detail::model_move_leaf<t_type> && detail::contains_borrowable_json<t_type>) {
            detail::retain_model_text(*this);
        }
    }

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(!detail::nothrow_model_move_leaf<t_type>)
    {
        return detail::model_move_guard::owns(items_, address);
    }

    void emplace_parsed(t_type&& value) {
        items_.emplace_back(std::move(value));
    }

    std::vector<t_type> items_;
};

template <>
class array<bool> final {
public:
    using value_type = bool;
    using size_type = std::size_t;
    using difference_type = std::ptrdiff_t;
    using reference = bool&;
    using const_reference = const bool&;
    using iterator = bool*;
    using const_iterator = const bool*;

    array() noexcept = default;

    template <std::same_as<std::vector<bool>> vector_type>
    explicit array(vector_type&& items) {
        assign(std::move(items));
    }

    array(const array&) = delete;
    array& operator=(const array&) = delete;

    array(array&& other) noexcept :
        data_(std::move(other.data_)),
        size_(std::exchange(other.size_, 0)),
        capacity_(std::exchange(other.capacity_, 0)) {}

    array& operator=(array&& other) noexcept {
        if (this != &other) {
            data_ = std::move(other.data_);
            size_ = std::exchange(other.size_, 0);
            capacity_ = std::exchange(other.capacity_, 0);
        }
        return *this;
    }

    ~array() = default;

    [[nodiscard]] array clone() const {
        array copy;
        if (size_ != 0) {
            copy.data_ = std::make_unique<bool[]>(size_);
            std::copy_n(data_.get(), size_, copy.data_.get());
            copy.size_ = size_;
            copy.capacity_ = size_;
        }
        return copy;
    }

    [[nodiscard]] bool empty() const noexcept {
        return size_ == 0;
    }

    [[nodiscard]] size_type size() const noexcept {
        return size_;
    }

    [[nodiscard]] size_type capacity() const noexcept {
        return capacity_;
    }

    [[nodiscard]] reference operator[](size_type index) & noexcept RUVIA_LIFETIMEBOUND {
        return data_[index];
    }
    [[nodiscard]] const_reference operator[](size_type index) const& noexcept RUVIA_LIFETIMEBOUND {
        return data_[index];
    }
    const_reference operator[](size_type) const&& = delete;

    [[nodiscard]] reference front() & noexcept RUVIA_LIFETIMEBOUND {
        return data_[0];
    }
    [[nodiscard]] const_reference front() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_[0];
    }
    const_reference front() const&& = delete;

    [[nodiscard]] reference back() & noexcept RUVIA_LIFETIMEBOUND {
        return data_[size_ - 1];
    }
    [[nodiscard]] const_reference back() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_[size_ - 1];
    }
    const_reference back() const&& = delete;

    [[nodiscard]] iterator begin() & noexcept RUVIA_LIFETIMEBOUND {
        return data_.get();
    }
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_.get();
    }
    iterator begin() const&& = delete;

    [[nodiscard]] iterator end() & noexcept RUVIA_LIFETIMEBOUND {
        return data_.get() + size_;
    }
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return data_.get() + size_;
    }
    iterator end() const&& = delete;

    void reserve(size_type count) & {
        if (count <= capacity_) {
            return;
        }
        auto next = std::make_unique<bool[]>(count);
        if (size_ != 0) {
            std::copy_n(data_.get(), size_, next.get());
        }
        data_ = std::move(next);
        capacity_ = count;
    }
    void reserve(size_type) && = delete;

    void clear() & noexcept {
        size_ = 0;
    }
    void clear() && = delete;

    void resize(size_type count) & {
        resize(count, false);
    }
    void resize(size_type) && = delete;

    void resize(size_type count, bool value) & {
        if (count <= size_) {
            size_ = count;
            return;
        }
        reserve(count);
        std::fill_n(data_.get() + size_, count - size_, value);
        size_ = count;
    }
    void resize(size_type, bool) && = delete;

    [[nodiscard]] std::span<const bool> items() const& noexcept RUVIA_LIFETIMEBOUND {
        return {data_.get(), size_};
    }
    std::span<const bool> items() const&& = delete;

    template <std::same_as<std::vector<bool>> vector_type>
    void assign(vector_type&& value) & {
        const auto count = value.size();
        if (count == 0) {
            value.clear();
            data_.reset();
            size_ = 0;
            capacity_ = 0;
            return;
        }
        auto next = std::make_unique<bool[]>(count);
        for (size_type i = 0; i < count; ++i) {
            next[i] = static_cast<bool>(value[i]);
        }
        value.clear();
        data_ = std::move(next);
        size_ = count;
        capacity_ = count;
    }
    template <std::same_as<std::vector<bool>> vector_type>
    void assign(vector_type&&) && = delete;

    [[nodiscard]] std::vector<bool> take_items() && {
        std::vector<bool> result;
        if (size_ != 0) {
            result.reserve(size_);
            for (size_type i = 0; i < size_; ++i) {
                result.push_back(data_[i]);
            }
        }
        data_.reset();
        size_ = 0;
        capacity_ = 0;
        return result;
    }
    std::vector<bool> take_items() & = delete;

    template <typename... args_type>
    reference emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const bool prepared = detail::make_model_value<bool>(std::forward<args_type>(args)...);
        grow_for_append();
        data_[size_] = prepared;
        return data_[size_++];
    }
    template <typename... args_type>
    reference emplace_back(args_type&&...) && = delete;

    template <std::same_as<bool> bool_type>
    void push_back(bool_type value) & {
        (void)emplace_back(value);
    }
    template <std::same_as<bool> bool_type>
    void push_back(bool_type) && = delete;

    friend bool operator==(const array& left, const array& right) noexcept {
        return left.size_ == right.size_ && std::equal(left.begin(), left.end(), right.begin());
    }

private:
    friend struct detail::model_value_factory;

    void grow_for_append() {
        if (size_ < capacity_) {
            return;
        }
        constexpr size_type max_count = (std::numeric_limits<size_type>::max)() / 2;
        if (capacity_ > max_count) {
            throw std::length_error("model bool array is too large");
        }
        const size_type next_capacity = capacity_ == 0 ? size_type{4} : capacity_ * 2;
        reserve(next_capacity);
    }

    void emplace_parsed(bool value) {
        grow_for_append();
        data_[size_++] = value;
    }

    std::unique_ptr<bool[]> data_{};
    size_type size_{0};
    size_type capacity_{0};
};

namespace detail {

template <typename t_type>
inline constexpr bool adopts_model_argument<array<t_type>, std::vector<t_type>> = true;

}  // namespace detail

template <typename t_type>
class boxed_array final {
    static constexpr bool nothrow_move_assign = detail::nothrow_model_move_leaf<t_type>;

    template <bool const_value>
    class iterator_type final {
    public:
        using inner_iterator_type = std::conditional_t<const_value, typename std::vector<std::unique_ptr<t_type>>::const_iterator, typename std::vector<std::unique_ptr<t_type>>::iterator>;
        using difference_type = typename inner_iterator_type::difference_type;
        using value_type = t_type;
        using reference = std::conditional_t<const_value, const t_type&, t_type&>;
        using pointer = std::conditional_t<const_value, const t_type*, t_type*>;
        using iterator_category = std::forward_iterator_tag;

        iterator_type() noexcept = default;

        explicit iterator_type(inner_iterator_type current) noexcept :
            current_(current) {}

        reference operator*() const noexcept {
            return **current_;
        }

        pointer operator->() const noexcept {
            return current_->get();
        }

        iterator_type& operator++() noexcept {
            ++current_;
            return *this;
        }

        iterator_type operator++(int) noexcept {
            auto copy = *this;
            ++current_;
            return copy;
        }

        friend bool operator==(const iterator_type& left, const iterator_type& right) noexcept {
            return left.current_ == right.current_;
        }

    private:
        inner_iterator_type current_{};
    };

public:
    using value_type = t_type;
    using iterator = iterator_type<false>;
    using const_iterator = iterator_type<true>;

    boxed_array() noexcept = default;

    boxed_array(const boxed_array&) = delete;
    boxed_array& operator=(const boxed_array&) = delete;

    boxed_array(boxed_array&& other) noexcept :
        items_(std::move(other.items_)) {
        other.items_.clear();
    }

    boxed_array& operator=(boxed_array&& other) noexcept(nothrow_move_assign) {
        if (this != &other) {
            detail::model_move_guard::prepare_replacement(other, *this);
            std::vector<std::unique_ptr<t_type>> moved(std::move(other.items_));
            other.items_.clear();
            items_ = std::move(moved);
        }
        return *this;
    }

    ~boxed_array() = default;

    [[nodiscard]] boxed_array clone() const {
        boxed_array copy;
        copy.reserve(size());
        for (const auto& value : *this) {
            copy.emplace_parsed(detail::clone_model_value(value));
        }
        return copy;
    }

    [[nodiscard]] bool empty() const noexcept {
        return items_.empty();
    }

    [[nodiscard]] std::size_t size() const noexcept {
        return items_.size();
    }

    [[nodiscard]] const t_type& operator[](std::size_t index) const& noexcept RUVIA_LIFETIMEBOUND {
        return *items_[index];
    }
    [[nodiscard]] t_type& operator[](std::size_t index) & noexcept RUVIA_LIFETIMEBOUND {
        return *items_[index];
    }
    [[nodiscard]] const t_type& operator[](std::size_t) const&& = delete;

    [[nodiscard]] const t_type& front() const& noexcept RUVIA_LIFETIMEBOUND {
        return *items_.front();
    }
    [[nodiscard]] t_type& front() & noexcept RUVIA_LIFETIMEBOUND {
        return *items_.front();
    }
    [[nodiscard]] const t_type& front() const&& = delete;

    [[nodiscard]] const t_type& back() const& noexcept RUVIA_LIFETIMEBOUND {
        return *items_.back();
    }
    [[nodiscard]] t_type& back() & noexcept RUVIA_LIFETIMEBOUND {
        return *items_.back();
    }
    [[nodiscard]] const t_type& back() const&& = delete;

    [[nodiscard]] iterator begin() & noexcept RUVIA_LIFETIMEBOUND {
        return iterator(items_.begin());
    }
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_iterator(items_.begin());
    }
    void begin() const&& = delete;

    [[nodiscard]] iterator end() & noexcept RUVIA_LIFETIMEBOUND {
        return iterator(items_.end());
    }
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_iterator(items_.end());
    }
    void end() const&& = delete;

    void clear() & noexcept {
        items_.clear();
    }
    void clear() && = delete;

    void reserve(std::size_t count) & {
        items_.reserve(count);
    }
    void reserve(std::size_t) && = delete;

    void resize(std::size_t count) & {
        const auto old_size = size();
        if (count < old_size) {
            detail::retain_model_prefix(*this, count);
            items_.resize(count);
            return;
        }
        reserve(count);
        try {
            while (size() < count) {
                emplace_back();
            }
        } catch (...) {
            items_.resize(old_size);
            throw;
        }
    }
    void resize(std::size_t) && = delete;

    template <typename... args_type>
    t_type& emplace_back(args_type&&... args) & RUVIA_LIFETIMEBOUND {
        return emplace_parsed(detail::prepare_model_element<t_type>(*this, std::forward<args_type>(args)...));
    }
    template <typename... args_type>
    t_type& emplace_back(args_type&&...) && = delete;

    void push_back(const t_type& value) & {
        (void)emplace_back(value);
    }
    void push_back(const t_type&) && = delete;

    void push_back(t_type&& value) & {
        (void)emplace_back(std::move(value));
    }
    void push_back(t_type&&) && = delete;

    friend bool operator==(const boxed_array& left, const boxed_array& right) {
        if (left.size() != right.size()) {
            return false;
        }
        for (std::size_t i = 0; i < left.size(); ++i) {
            if (!(left[i] == right[i])) {
                return false;
            }
        }
        return true;
    }

private:
    friend struct detail::model_value_factory;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(!detail::nothrow_model_move_leaf<t_type>)
    {
        for (const auto& item : items_) {
            if (detail::address_within_range(address, item.get(), sizeof(t_type)) || detail::model_move_guard::owns(*item, address)) {
                return true;
            }
        }
        return false;
    }

    template <typename input_type>
    t_type& emplace_parsed(input_type&& value) {
        if (size() == items_.capacity()) {
            if (size() == items_.max_size()) {
                throw std::length_error("model boxed array is too large");
            }
            const auto growth = (std::min)((std::max)(size(), std::size_t{1}), items_.max_size() - size());
            items_.reserve(size() + growth);
        }
        auto stored = std::make_unique<t_type>(std::forward<input_type>(value));
        auto& ref = *stored;
        items_.push_back(std::move(stored));
        return ref;
    }

    std::vector<std::unique_ptr<t_type>> items_;
};

// Move-only insertion-ordered string-keyed map for dynamic JSON dictionaries
// (`map<string>`, `map<int64_t>`, `map<MyModel>`, etc.).
template <typename v_type>
class map final {
public:
    class entry_type;

    class entry_key final {
        friend class map;
        friend class entry_type;
        string text_;
        explicit entry_key(string&& key) noexcept :
            text_(std::move(key)) {}
        entry_key(entry_key&&) = default;
        entry_key& operator=(entry_key&&) = default;

    public:
        [[nodiscard]] std::string_view view() const& noexcept RUVIA_LIFETIMEBOUND {
            return text_.view();
        }
        std::string_view view() const&& = delete;
        [[nodiscard]] const char* data() const& noexcept RUVIA_LIFETIMEBOUND {
            return text_.data();
        }
        const char* data() const&& = delete;
        [[nodiscard]] std::size_t size() const noexcept {
            return text_.size();
        }
        [[nodiscard]] bool empty() const noexcept {
            return text_.empty();
        }
        [[nodiscard]] string clone() const {
            return text_.clone();
        }
        operator const string&() const& noexcept RUVIA_LIFETIMEBOUND {
            return text_;
        }
        operator const string&() const&& = delete;
        operator std::string_view() const& noexcept RUVIA_LIFETIMEBOUND {
            return text_.view();
        }
        operator std::string_view() const&& = delete;

        friend bool operator==(const entry_key&, const entry_key&) = default;
        friend bool operator==(const entry_key& left, std::string_view right) noexcept {
            return left.text_ == right;
        }
        template <std::same_as<string> text_type>
        friend bool operator==(const entry_key& left, const text_type& right) noexcept {
            return left.text_ == right;
        }
    };

    class entry_type {
        friend class map;

        entry_type(string&& key, v_type&& value) :
            key_(std::move(key)),
            value_(std::move(value)) {}
        entry_type(entry_type&&) = default;
        entry_type& operator=(entry_type&&) = default;

    public:
        entry_key key_;
        v_type value_;

        friend bool operator==(const entry_type& left, const entry_type& right) {
            return left.key_ == right.key_ && left.value_ == right.value_;
        }
    };

private:
    // Only storage relocation may move a key. Iterators expose the base entry
    // by reference, so moving or assigning an entire entry cannot bypass the index.
    struct stored_entry final : entry_type {
        stored_entry(string&& key, v_type&& value) :
            entry_type(std::move(key), std::move(value)) {}
    };

    template <bool is_const>
    class entry_iterator final {
        using inner_iterator = std::conditional_t<is_const, typename std::vector<stored_entry>::const_iterator, typename std::vector<stored_entry>::iterator>;
        inner_iterator current_{};
        friend class map;
        template <bool>
        friend class entry_iterator;
        explicit entry_iterator(inner_iterator current) noexcept :
            current_(current) {}

    public:
        using difference_type = std::ptrdiff_t;
        using value_type = entry_type;
        using pointer = std::conditional_t<is_const, const entry_type*, entry_type*>;
        using reference = std::conditional_t<is_const, const entry_type&, entry_type&>;
        using iterator_category = std::random_access_iterator_tag;

        entry_iterator() noexcept = default;
        template <bool other_const>
            requires(is_const && !other_const)
        entry_iterator(entry_iterator<other_const> other) noexcept :
            current_(other.current_) {}

        reference operator*() const noexcept {
            return *current_;
        }
        pointer operator->() const noexcept {
            return std::addressof(**this);
        }
        reference operator[](difference_type n) const noexcept {
            return current_[n];
        }
        entry_iterator& operator++() noexcept {
            ++current_;
            return *this;
        }
        entry_iterator& operator--() noexcept {
            --current_;
            return *this;
        }
        entry_iterator operator++(int) noexcept {
            auto old = *this;
            ++*this;
            return old;
        }
        entry_iterator operator--(int) noexcept {
            auto old = *this;
            --*this;
            return old;
        }
        entry_iterator& operator+=(difference_type n) noexcept {
            current_ += n;
            return *this;
        }
        entry_iterator& operator-=(difference_type n) noexcept {
            current_ -= n;
            return *this;
        }
        friend entry_iterator operator+(entry_iterator it, difference_type n) noexcept {
            return it += n;
        }
        friend entry_iterator operator+(difference_type n, entry_iterator it) noexcept {
            return it += n;
        }
        friend entry_iterator operator-(entry_iterator it, difference_type n) noexcept {
            return it -= n;
        }
        friend difference_type operator-(entry_iterator a, entry_iterator b) noexcept {
            return a.current_ - b.current_;
        }
        friend auto operator<=>(const entry_iterator&, const entry_iterator&) = default;
    };

    static constexpr bool nothrow_move_assign = detail::nothrow_model_move_leaf<v_type>;

public:
    using mapped_type = v_type;
    using value_type = entry_type;
    using size_type = std::size_t;
    using iterator = entry_iterator<false>;
    using const_iterator = entry_iterator<true>;

    map() noexcept = default;
    map(const map&) = delete;
    map& operator=(const map&) = delete;

    map(map&& other) noexcept :
        entries_(std::move(other.entries_)),
        buckets_(std::move(other.buckets_)),
        tombstones_(std::exchange(other.tombstones_, 0)) {
        other.entries_.clear();
        other.buckets_.clear();
    }

    map& operator=(map&& other) noexcept(nothrow_move_assign) {
        if (this != &other) {
            detail::model_move_guard::prepare_replacement(other, *this);
            auto moved_entries = std::move(other.entries_);
            std::vector<std::uint32_t> moved_buckets(std::move(other.buckets_));
            const auto moved_tombstones = std::exchange(other.tombstones_, 0);
            other.entries_.clear();
            other.buckets_.clear();
            entries_ = std::move(moved_entries);
            buckets_ = std::move(moved_buckets);
            tombstones_ = moved_tombstones;
        }
        return *this;
    }

    ~map() = default;

    [[nodiscard]] map clone() const {
        map copy;
        copy.entries_.reserve(size());
        if (size() > small_map_limit) {
            copy.rehash_to(bucket_size_for(size()));
        }
        for (const auto& entry : entries_) {
            copy.entries_.emplace_back(entry.key_.clone(), detail::clone_model_value(entry.value_));
            if (!copy.buckets_.empty()) {
                copy.insert_bucket_for_index(static_cast<std::uint32_t>(copy.entries_.size() - 1), detail::hash_map_key(copy.entries_.back().key_.view()));
            }
        }
        return copy;
    }

    [[nodiscard]] bool empty() const noexcept {
        return entries_.empty();
    }

    [[nodiscard]] size_type size() const noexcept {
        return entries_.size();
    }

    void reserve(size_type count) & {
        ensure_bucket_capacity_for_insert(count);
        if (count > entries_.capacity()) {
            detail::retain_model_text(*this);
            entries_.reserve(count);
        }
    }
    void reserve(size_type) && = delete;

    void clear() & noexcept {
        entries_.clear();
        buckets_.clear();
        tombstones_ = 0;
    }
    void clear() && = delete;

    [[nodiscard]] iterator begin() & noexcept RUVIA_LIFETIMEBOUND {
        return iterator(entries_.begin());
    }
    [[nodiscard]] const_iterator begin() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_iterator(entries_.begin());
    }
    iterator begin() const&& = delete;

    [[nodiscard]] iterator end() & noexcept RUVIA_LIFETIMEBOUND {
        return iterator(entries_.end());
    }
    [[nodiscard]] const_iterator end() const& noexcept RUVIA_LIFETIMEBOUND {
        return const_iterator(entries_.end());
    }
    iterator end() const&& = delete;

    [[nodiscard]] bool contains(std::string_view key) const noexcept {
        return locate_key(key).index_ != entries_.size();
    }

    [[nodiscard]] v_type* find(std::string_view key) & noexcept RUVIA_LIFETIMEBOUND {
        const auto index = locate_key(key).index_;
        return index < entries_.size() ? std::addressof(entries_[index].value_) : nullptr;
    }
    [[nodiscard]] const v_type* find(std::string_view key) const& noexcept RUVIA_LIFETIMEBOUND {
        const auto index = locate_key(key).index_;
        return index < entries_.size() ? std::addressof(entries_[index].value_) : nullptr;
    }
    const v_type* find(std::string_view) const&& = delete;

    [[nodiscard]] v_type& at(std::string_view key) & RUVIA_LIFETIMEBOUND {
        auto* found = find(key);
        if (found == nullptr) {
            throw std::out_of_range("ruvia::map key not found");
        }
        return *found;
    }
    [[nodiscard]] const v_type& at(std::string_view key) const& RUVIA_LIFETIMEBOUND {
        const auto* found = find(key);
        if (found == nullptr) {
            throw std::out_of_range("ruvia::map key not found");
        }
        return *found;
    }
    const v_type& at(std::string_view) const&& = delete;

    template <typename... args_type>
    v_type& insert_or_assign(std::string_view key, args_type&&... args) & RUVIA_LIFETIMEBOUND {
        const auto position = locate_key(key);
        if (position.index_ < entries_.size()) {
            auto prepared = detail::prepare_model_element<v_type>(*this, std::forward<args_type>(args)...);
            auto& existing = entries_[position.index_].value_;
            retain_survivors(existing);
            existing = std::move(prepared);
            return existing;
        }
        string owned_key(key);
        auto prepared = detail::prepare_model_element<v_type>(*this, std::forward<args_type>(args)...);
        if (entries_.size() == entries_.capacity()) {
            detail::retain_model_text(*this);
        }
        return append_unique(std::move(owned_key), std::move(prepared), position.hash_);
    }
    template <typename... args_type>
    v_type& insert_or_assign(std::string_view, args_type&&...) && = delete;

    bool erase(std::string_view key) & noexcept(std::is_nothrow_move_assignable_v<stored_entry>) {
        const auto position = locate_key(key);
        const auto index = position.index_;
        if (index == entries_.size()) {
            return false;
        }
        retain_survivors(entries_[index].value_);
        if constexpr (std::is_nothrow_move_assignable_v<stored_entry>) {
            entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(index));
        } else {
            // A throwing value assignment must not shift keys out of their buckets.
            for (size_type i = index + 1; i < entries_.size(); ++i) {
                entries_[i - 1].value_ = std::move(entries_[i].value_);
            }
            for (size_type i = index + 1; i < entries_.size(); ++i) {
                entries_[i - 1].key_ = std::move(entries_[i].key_);
            }
            entries_.pop_back();
        }
        if (entries_.size() <= small_map_limit) {
            buckets_.clear();
            tombstones_ = 0;
            return true;
        }
        buckets_[position.slot_] = tombstone_bucket;
        ++tombstones_;
        for (auto& bucket : buckets_) {
            if (bucket < tombstone_bucket && bucket > index) {
                --bucket;
            }
        }
        return true;
    }
    bool erase(std::string_view) && = delete;

    friend bool operator==(const map& left, const map& right) {
        if (left.size() != right.size()) {
            return false;
        }
        if (left.empty()) {
            return true;
        }
        for (const auto& entry : left.entries_) {
            const auto* found = right.find(entry.key_.view());
            if (found == nullptr || !(*found == entry.value_)) {
                return false;
            }
        }
        return true;
    }

private:
    friend struct detail::model_value_factory;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(!detail::nothrow_model_move_leaf<v_type>)
    {
        if (detail::address_within_range(address, entries_.data(), entries_.size() * sizeof(stored_entry))) {
            return true;
        }
        if constexpr (detail::model_move_guard::can_own<v_type>) {
            for (const auto& entry : entries_) {
                if (detail::model_move_guard::owns(entry.value_, address)) {
                    return true;
                }
            }
        }
        return false;
    }

    static constexpr size_type small_map_limit = 8;
    static constexpr std::uint32_t empty_bucket = (std::numeric_limits<std::uint32_t>::max)();
    static constexpr std::uint32_t tombstone_bucket = empty_bucket - 1;
    static constexpr size_type max_indexed_entries = static_cast<size_type>(tombstone_bucket);

    // Even an earlier entry can borrow a later key, value or decoded JSON name.
    void retain_survivors(const v_type& removed) {
        if constexpr (detail::contains_borrowable_json<v_type>) {
            detail::model_text_retention<map>::own(*this, removed);
        }
    }

    struct key_position final {
        size_type index_;
        size_type slot_{};
        std::uint64_t hash_{};
    };

    [[nodiscard]] static size_type bucket_size_for(size_type needed_entries) {
        if (needed_entries > max_indexed_entries) {
            throw std::length_error("ruvia::map is too large");
        }
        size_type capacity = 32;
        while ((capacity / 4) * 3 < needed_entries) {
            if (capacity > (std::numeric_limits<size_type>::max)() / 2) {
                throw std::length_error("ruvia::map is too large");
            }
            capacity *= 2;
        }
        return capacity;
    }

    [[nodiscard]] key_position locate_key(std::string_view key) const noexcept {
        if (buckets_.empty()) {
            for (size_type i = 0; i < entries_.size(); ++i) {
                if (entries_[i].key_.view() == key) {
                    return {.index_ = i};
                }
            }
            return {.index_ = entries_.size()};
        }
        const auto hash = detail::hash_map_key(key);
        const size_type mask = buckets_.size() - 1;
        size_type slot = static_cast<size_type>(hash) & mask;
        while (true) {
            const auto bucket = buckets_[slot];
            if (bucket == empty_bucket) {
                return {.index_ = entries_.size(), .hash_ = hash};
            }
            if (bucket != tombstone_bucket && entries_[bucket].key_.view() == key) {
                return {.index_ = bucket, .slot_ = slot, .hash_ = hash};
            }
            slot = (slot + 1) & mask;
        }
    }

    void rehash_to(size_type bucket_count) {
        std::vector<std::uint32_t> next(bucket_count, empty_bucket);
        const size_type mask = bucket_count - 1;
        for (size_type i = 0; i < entries_.size(); ++i) {
            const std::uint64_t hash = detail::hash_map_key(entries_[i].key_.view());
            size_type slot = static_cast<size_type>(hash) & mask;
            while (next[slot] != empty_bucket) {
                slot = (slot + 1) & mask;
            }
            next[slot] = static_cast<std::uint32_t>(i);
        }
        buckets_ = std::move(next);
        tombstones_ = 0;
    }

    void ensure_bucket_capacity_for_insert(size_type next_entry_count) {
        if (next_entry_count > max_indexed_entries) {
            throw std::length_error("ruvia::map is too large");
        }
        if (buckets_.empty()) {
            if (next_entry_count <= small_map_limit) {
                return;
            }
            rehash_to(bucket_size_for(next_entry_count));
            return;
        }
        if (next_entry_count + tombstones_ > (buckets_.size() / 4) * 3) {
            rehash_to(bucket_size_for(next_entry_count));
        }
    }

    void insert_bucket_for_index(std::uint32_t index, std::uint64_t hash) noexcept {
        const size_type mask = buckets_.size() - 1;
        size_type slot = static_cast<size_type>(hash) & mask;
        while (buckets_[slot] < tombstone_bucket) {
            slot = (slot + 1) & mask;
        }
        if (buckets_[slot] == tombstone_bucket) {
            --tombstones_;
        }
        buckets_[slot] = index;
    }

    template <typename input_type>
    v_type& append_unique(string&& key, input_type&& value, std::uint64_t hash) {
        ensure_bucket_capacity_for_insert(entries_.size() + 1);
        if (!buckets_.empty() && hash == 0) {
            hash = detail::hash_map_key(key.view());
        }
        entries_.emplace_back(std::move(key), std::forward<input_type>(value));
        if (!buckets_.empty()) {
            insert_bucket_for_index(static_cast<std::uint32_t>(entries_.size() - 1), hash);
        }
        return entries_.back().value_;
    }

    std::vector<stored_entry> entries_;
    std::vector<std::uint32_t> buckets_;
    size_type tombstones_{0};
};

namespace detail {

struct model_value_factory final {
    template <typename target_type>
    static void emplace_parsed(target_type& target, typename target_type::value_type&& value) {
        target.emplace_parsed(std::move(value));
    }

    template <typename v_type>
    [[nodiscard]] static auto prepare_map_key(const map<v_type>& target, std::string_view key) noexcept {
        return target.locate_key(key);
    }

    template <typename v_type>
    static void emplace_parsed_map_new(map<v_type>& target, string&& key, v_type&& value, std::uint64_t hash) {
        target.append_unique(std::move(key), std::move(value), hash);
    }
};

template <typename>
inline constexpr bool always_false = false;

template <typename t_type>
inline constexpr bool is_ruvia_string = std::is_same_v<std::remove_cvref_t<t_type>, string>;

template <typename t_type>
inline constexpr bool is_ruvia_bytes = std::is_same_v<std::remove_cvref_t<t_type>, bytes>;

template <typename t_type>
inline constexpr bool is_ruvia_uuid = std::is_same_v<std::remove_cvref_t<t_type>, uuid>;

template <typename t_type>
inline constexpr bool is_ruvia_decimal = std::is_same_v<std::remove_cvref_t<t_type>, decimal>;

template <typename t_type>
struct ruvia_array_traits final : std::false_type {};

template <typename element_type>
struct ruvia_array_traits<array<element_type>> final : std::true_type {
    using value_type = element_type;
};
template <typename t_type>
inline constexpr bool is_ruvia_array = ruvia_array_traits<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
struct ruvia_boxed_array_traits final : std::false_type {};

template <typename element_type>
struct ruvia_boxed_array_traits<boxed_array<element_type>> final : std::true_type {
    using value_type = element_type;
};
template <typename t_type>
inline constexpr bool is_ruvia_boxed_array = ruvia_boxed_array_traits<std::remove_cvref_t<t_type>>::value;

template <typename t_type>
struct ruvia_map_traits final : std::false_type {};

template <typename mapped_type>
struct ruvia_map_traits<map<mapped_type>> final : std::true_type {
    using value_type = mapped_type;
};
template <typename t_type>
inline constexpr bool is_ruvia_map = ruvia_map_traits<std::remove_cvref_t<t_type>>::value;

}  // namespace detail
}  // namespace ruvia
