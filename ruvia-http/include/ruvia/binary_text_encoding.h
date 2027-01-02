#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>

#include "ruvia/byte_view.h"

namespace ruvia {

namespace detail {

// Forward decoders may compact in place, but must not overwrite unread input.
template <typename element_type>
[[nodiscard]] constexpr bool starts_inside_encoded_text(std::string_view input, element_type* output) noexcept {
    if (!std::is_constant_evaluated()) {
        return input.size() > 1 && address_within_range(output, input.data() + 1, input.size() - 1);
    }
    // Unrelated pointers cannot be ordered in a constant expression. Only
    // char output can alias the input without a reinterpret_cast in C++20.
    if constexpr (std::is_same_v<element_type, char>) {
        for (std::size_t i = 1; i < input.size(); ++i) {
            if (output == input.data() + i) {
                return true;
            }
        }
    }
    return false;
}

[[nodiscard]] inline std::size_t forward_encoded_groups(const void* output, const void* input, std::size_t encoded_bytes, std::size_t groups) noexcept {
    if (!address_within_range(input, output, encoded_bytes)) {
        return 0;
    }
    const auto distance = static_cast<std::size_t>(static_cast<const std::byte*>(input) - static_cast<const std::byte*>(output));
    return distance < groups ? distance : groups;
}

struct digit_table final {
    std::array<std::int8_t, 256> values_{};

    constexpr explicit digit_table(std::string_view alphabet, std::string_view alternate = {}) noexcept {
        values_.fill(-1);
        for (const auto digits : {alphabet, alternate}) {
            for (std::size_t i = 0; i < digits.size(); ++i) {
                values_[static_cast<unsigned char>(digits[i])] = static_cast<std::int8_t>(i);
            }
        }
    }

    [[nodiscard]] constexpr int operator()(char c) const noexcept {
        return values_[static_cast<unsigned char>(c)];
    }
};

inline constexpr std::string_view lower_hex_alphabet = "0123456789abcdef";
inline constexpr std::string_view upper_hex_alphabet = "0123456789ABCDEF";
inline constexpr digit_table hex_decode_table(lower_hex_alphabet, upper_hex_alphabet);

}  // namespace detail

// Decode one hex digit (either case); returns -1 for a non-hex character.
[[nodiscard]] constexpr int decode_hex_nibble(char c) noexcept {
    return detail::hex_decode_table(c);
}

// Encode the low nibble of `value` as a hex digit. Two case-specific functions
// keep the case selection at the call site: percent-encoding needs uppercase
// (RFC 3986 section 2.1), token/hash encoders conventionally use lowercase.
[[nodiscard]] constexpr char lower_hex_digit(int value) noexcept {
    return detail::lower_hex_alphabet[value & 0x0F];
}

[[nodiscard]] constexpr char upper_hex_digit(int value) noexcept {
    return detail::upper_hex_alphabet[value & 0x0F];
}

// Allocation-free bulk decoding. Requires an even digit count and enough
// output space. Invalid input may leave a decoded prefix in output. In-place
// decoding is supported; output beginning inside unread input is rejected.
[[nodiscard]] constexpr std::optional<std::size_t> decode_hex(std::string_view input, mutable_byte_view output) noexcept {
    if (input.size() % 2 != 0 || input.size() / 2 > output.size()) {
        return std::nullopt;
    }
    if (detail::starts_inside_encoded_text(input, output.data())) {
        return std::nullopt;
    }
    for (std::size_t i = 0; i < input.size() / 2; ++i) {
        const auto high = decode_hex_nibble(input[2 * i]);
        const auto low = decode_hex_nibble(input[2 * i + 1]);
        if ((high | low) < 0) {
            return std::nullopt;
        }
        output[i] = static_cast<std::byte>((high << 4) | low);
    }
    return input.size() / 2;
}

// The required length counts hex digits, not decoded bytes.
[[nodiscard]] constexpr bool is_lower_hex(std::string_view input, std::size_t required_length) noexcept {
    if (input.size() != required_length) {
        return false;
    }
    for (const char c : input) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) {
            return false;
        }
    }
    return true;
}

namespace detail {

template <bool uppercase>
inline constexpr auto hex_pairs = [] {
    constexpr auto digits = uppercase ? upper_hex_alphabet : lower_hex_alphabet;
    std::array<std::array<char, 2>, 256> pairs{};
    for (std::size_t i = 0; i < pairs.size(); ++i) {
        pairs[i] = {digits[i >> 4], digits[i & 0x0F]};
    }
    return pairs;
}();

template <bool uppercase>
constexpr std::string_view encode_hex_into(std::span<char> output RUVIA_LIFETIMEBOUND, byte_view bytes) {
    if (bytes.size() > output.size() / 2) {
        throw std::invalid_argument("hex output buffer is too small");
    }
    char* const dst = output.data();
    const auto encode_byte = [dst, bytes](std::size_t index) noexcept {
        const auto& pair = hex_pairs<uppercase>[std::to_integer<unsigned char>(bytes[index])];
        dst[2 * index] = pair[0];
        dst[2 * index + 1] = pair[1];
    };
    auto forward_bytes = bytes.size();
    if (!std::is_constant_evaluated()) {
        forward_bytes = forward_encoded_groups(dst, bytes.data(), 2 * bytes.size(), bytes.size());
    }
    for (auto end = bytes.size(); end != forward_bytes;) {
        encode_byte(--end);
    }
    for (std::size_t index = 0; index != forward_bytes; ++index) {
        encode_byte(index);
    }
    return {dst, 2 * bytes.size()};
}

// Rebind a source in the old prefix after growth. resize writes the same
// zero at the old terminator, which may itself be the last input byte.
[[nodiscard]] inline byte_view grow_encoded_output(std::string& output, std::size_t size, byte_view input) {
    const auto data = as_chars(input).data();
    const bool aliased = !input.empty() && address_within_closed_range(data, output.data(), output.size());
    const auto offset = aliased ? static_cast<std::size_t>(data - output.data()) : 0;
    output.resize(size);
    return aliased ? as_bytes(std::string_view(output.data() + offset, input.size())) : input;
}

template <bool uppercase>
inline void append_hex(std::string& output, byte_view bytes) {
    const auto start = output.size();
    if (bytes.size() > (output.max_size() - start) / 2) {
        throw std::length_error("hex output length is not representable");
    }
    const auto source = grow_encoded_output(output, start + bytes.size() * 2, bytes);
    (void)encode_hex_into<uppercase>(std::span<char>(output).subspan(start), source);
}

}  // namespace detail

// Writes 2 * bytes.size() digits at the start of `output` and returns that
// prefix. Output may overlap input anywhere, including in place. Throws
// std::invalid_argument before writing when `output` is too small.
[[nodiscard]] constexpr std::string_view encode_lower_hex(std::span<char> output RUVIA_LIFETIMEBOUND, byte_view bytes) {
    return detail::encode_hex_into<false>(output, bytes);
}

[[nodiscard]] constexpr std::string_view encode_upper_hex(std::span<char> output RUVIA_LIFETIMEBOUND, byte_view bytes) {
    return detail::encode_hex_into<true>(output, bytes);
}

[[nodiscard]] inline std::string_view encode_lower_hex(std::span<char> output RUVIA_LIFETIMEBOUND, std::string_view bytes) {
    return encode_lower_hex(output, as_bytes(bytes));
}

[[nodiscard]] inline std::string_view encode_upper_hex(std::span<char> output RUVIA_LIFETIMEBOUND, std::string_view bytes) {
    return encode_upper_hex(output, as_bytes(bytes));
}

// Input may alias output, including its terminating NUL. Length overflow
// throws std::length_error without modifying output.
inline void append_lower_hex(std::string& output, byte_view bytes) {
    detail::append_hex<false>(output, bytes);
}

inline void append_upper_hex(std::string& output, byte_view bytes) {
    detail::append_hex<true>(output, bytes);
}

inline void append_lower_hex(std::string& output, std::string_view bytes) {
    append_lower_hex(output, as_bytes(bytes));
}

inline void append_upper_hex(std::string& output, std::string_view bytes) {
    append_upper_hex(output, as_bytes(bytes));
}

[[nodiscard]] inline std::string encode_lower_hex(byte_view bytes) {
    std::string out;
    append_lower_hex(out, bytes);
    return out;
}

[[nodiscard]] inline std::string encode_upper_hex(byte_view bytes) {
    std::string out;
    append_upper_hex(out, bytes);
    return out;
}

[[nodiscard]] inline std::string encode_lower_hex(std::string_view bytes) {
    return encode_lower_hex(as_bytes(bytes));
}

[[nodiscard]] inline std::string encode_upper_hex(std::string_view bytes) {
    return encode_upper_hex(as_bytes(bytes));
}

// RFC 4648 section 4 (standard) and section 5 (URL-safe) alphabets.
inline constexpr std::string_view base64_alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
inline constexpr std::string_view base64_url_alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

enum class base64_charset : std::uint8_t {
    standard,  // RFC 4648 section 4: '+' and '/'
    url_safe,  // RFC 4648 section 5: '-' and '_'
};

enum class base64_padding : std::uint8_t {
    required,   // '=' completes the final quantum; length is a multiple of 4
    forbidden,  // unpadded (RFC 4648 section 3.2), e.g. JWS base64url
};

enum class base64_decode_charset : std::uint8_t {
    standard,  // RFC 4648 section 4: '+' and '/'
    url_safe,  // RFC 4648 section 5: '-' and '_'
    both,      // Accept either alphabet, including mixed input.
};

enum class base64_decode_padding : std::uint8_t {
    required,   // '=' completes the final quantum; length is a multiple of 4
    forbidden,  // unpadded (RFC 4648 section 3.2), e.g. JWS base64url
    optional,   // Accept either complete padding or no padding.
};

namespace detail {

constexpr void require_base64_options(base64_charset charset, base64_padding padding) {
    if ((charset != base64_charset::standard && charset != base64_charset::url_safe) || (padding != base64_padding::required && padding != base64_padding::forbidden)) {
        throw std::invalid_argument("invalid base64 encoding options");
    }
}

}  // namespace detail

// Throws std::length_error on length overflow, std::invalid_argument for
// invalid padding options.
[[nodiscard]] constexpr std::size_t base64_encoded_size(std::size_t input_size, base64_padding padding = base64_padding::required) {
    if (padding != base64_padding::required && padding != base64_padding::forbidden) {
        throw std::invalid_argument("base64 encoding requires a valid padding policy");
    }
    const auto groups = input_size / 3;
    const auto remainder = input_size % 3;
    const std::size_t tail = remainder == 0 ? 0 : (padding == base64_padding::required ? 4 : remainder + 1);
    if (groups > ((std::numeric_limits<std::size_t>::max)() - tail) / 4) {
        throw std::length_error("base64 output length is not representable");
    }
    return groups * 4 + tail;
}

// The single base64 encoder. `output` must have room for
// base64_encoded_size(input.size(), padding) characters and may overlap
// `input` anywhere, including in place. Invalid options or an undersized
// `output` throw std::invalid_argument before any output is written.
[[nodiscard]] constexpr std::string_view base64_encode(std::span<char> output RUVIA_LIFETIMEBOUND, byte_view input, base64_charset charset = base64_charset::standard, base64_padding padding = base64_padding::required) {
    detail::require_base64_options(charset, padding);
    const auto encoded_size = base64_encoded_size(input.size(), padding);
    if (output.size() < encoded_size) {
        throw std::invalid_argument("base64 output buffer is too small");
    }
    char* const dst = output.data();
    const auto alphabet = charset == base64_charset::url_safe ? base64_url_alphabet : base64_alphabet;
    const auto groups = input.size() / 3;
    const auto remainder = input.size() % 3;
    // Save a partial group before expanding any overlapping full groups.
    std::uint32_t tail = 0;
    if (remainder != 0) {
        tail = std::to_integer<std::uint32_t>(input[groups * 3]) << 16;
        if (remainder == 2) {
            tail |= std::to_integer<std::uint32_t>(input[groups * 3 + 1]) << 8;
        }
    }
    const auto encode_group = [dst, input, alphabet](std::size_t group) noexcept {
        const auto* const bytes = input.data() + group * 3;
        const auto a = std::to_integer<unsigned int>(bytes[0]);
        const auto b = std::to_integer<unsigned int>(bytes[1]);
        const auto c = std::to_integer<unsigned int>(bytes[2]);
        auto* const digits = dst + group * 4;
        digits[0] = alphabet[a >> 2];
        digits[1] = alphabet[((a & 0x03) << 4) | (b >> 4)];
        digits[2] = alphabet[((b & 0x0F) << 2) | (c >> 6)];
        digits[3] = alphabet[c & 0x3F];
    };
    auto forward_groups = groups;
    if (!std::is_constant_evaluated()) {
        forward_groups = detail::forward_encoded_groups(dst, input.data(), encoded_size, groups);
    }
    for (auto group = groups; group != forward_groups;) {
        encode_group(--group);
    }
    for (std::size_t group = 0; group != forward_groups; ++group) {
        encode_group(group);
    }
    if (remainder != 0) {
        auto* const digits = dst + groups * 4;
        digits[0] = alphabet[tail >> 18];
        digits[1] = alphabet[(tail >> 12) & 0x3F];
        if (remainder == 2) {
            digits[2] = alphabet[(tail >> 6) & 0x3F];
        } else if (padding == base64_padding::required) {
            digits[2] = '=';
        }
        if (padding == base64_padding::required) {
            digits[3] = '=';
        }
    }
    return {dst, encoded_size};
}

[[nodiscard]] inline std::string_view base64_encode(std::span<char> output RUVIA_LIFETIMEBOUND, std::string_view input, base64_charset charset = base64_charset::standard, base64_padding padding = base64_padding::required) {
    return base64_encode(output, as_bytes(input), charset, padding);
}

[[nodiscard]] inline std::string base64_encode(byte_view input, base64_charset charset = base64_charset::standard, base64_padding padding = base64_padding::required) {
    detail::require_base64_options(charset, padding);
    const auto encoded_size = base64_encoded_size(input.size(), padding);
    if (encoded_size == 0) {
        return {};
    }
    std::string out(encoded_size, '\0');
    (void)base64_encode(std::span<char>(out.data(), out.size()), input, charset, padding);
    return out;
}

[[nodiscard]] inline std::string base64_encode(std::string_view input, base64_charset charset = base64_charset::standard, base64_padding padding = base64_padding::required) {
    return base64_encode(as_bytes(input), charset, padding);
}

// Appends complete quanta immediately, borrowing only the output. finish()
// flushes the final partial quantum once; destruction never writes to output.
class base64_encoder final {
public:
    explicit base64_encoder(std::string& output RUVIA_LIFETIMEBOUND, base64_charset charset = base64_charset::standard, base64_padding padding = base64_padding::required);
    base64_encoder(const base64_encoder&) = delete;
    base64_encoder& operator=(const base64_encoder&) = delete;

    void append(byte_view input);
    void append(std::string_view input) {
        append(as_bytes(input));
    }
    void finish();

private:
    std::string& output_;
    base64_charset charset_;
    base64_padding padding_;
    std::array<std::byte, 2> tail_{};
    std::uint8_t tail_size_{0};
    bool finished_{false};
};

namespace detail {

inline constexpr digit_table base64_digits(base64_alphabet);
inline constexpr digit_table base64_url_digits(base64_url_alphabet);
inline constexpr digit_table base64_mixed_digits(base64_alphabet, base64_url_alphabet);

}  // namespace detail

// Decode one standard-alphabet character to its 6-bit value; returns -1 for
// any other character, including the '=' pad.
[[nodiscard]] constexpr int base64_decode_char(char c) noexcept {
    return detail::base64_digits(c);
}

// URL-safe counterpart of base64_decode_char ('-' and '_' replace '+' and '/').
[[nodiscard]] constexpr int base64_url_decode_char(char c) noexcept {
    return detail::base64_url_digits(c);
}

// Upper bound of the decoded size of `input_size` characters; exact for valid
// unpadded input.
[[nodiscard]] constexpr std::size_t base64_decoded_size_bound(std::size_t input_size) noexcept {
    const auto remainder = input_size % 4;
    return input_size / 4 * 3 + (remainder == 0 ? 0 : remainder - 1);
}

// The single base64 decoder; allocation-free. Accepts only canonical input:
// characters of `charset`, '=' exactly as `padding` requires, no final
// quantum of one character, and zero unused bits in the final quantum
// (RFC 4648 section 3.5). Returns the decoded byte count, or nullopt for
// invalid input or an `output` too small for the decoded bytes. `output` may
// start at or before `input` (in-place decoding) or past its encoded
// characters; one starting inside them, after the first, would overwrite
// unread input and is rejected with nullopt before any write. Length and
// ownership policy belongs to the caller.
[[nodiscard]] constexpr std::optional<std::size_t> base64_decode(std::string_view input, mutable_byte_view output, base64_decode_charset charset = base64_decode_charset::standard, base64_decode_padding padding = base64_decode_padding::required) noexcept {
    if ((charset != base64_decode_charset::standard && charset != base64_decode_charset::url_safe && charset != base64_decode_charset::both) || (padding != base64_decode_padding::required && padding != base64_decode_padding::forbidden && padding != base64_decode_padding::optional)) {
        return std::nullopt;
    }
    auto data = input;
    if (padding == base64_decode_padding::required || (padding == base64_decode_padding::optional && input.ends_with('='))) {
        if (input.size() % 4 != 0) {
            return std::nullopt;
        }
        if (data.ends_with("==")) {
            data.remove_suffix(2);
        } else if (data.ends_with('=')) {
            data.remove_suffix(1);
        }
        // Padding only completes a partial final quantum.
        if (data.size() != input.size() && data.size() % 4 + (input.size() - data.size()) != 4) {
            return std::nullopt;
        }
    }
    const auto remainder = data.size() % 4;
    if (remainder == 1) {
        return std::nullopt;
    }
    const auto decoded_size = base64_decoded_size_bound(data.size());
    if (decoded_size > output.size()) {
        return std::nullopt;
    }
    if (detail::starts_inside_encoded_text(input, output.data())) {
        return std::nullopt;
    }
    const auto& value_of = charset == base64_decode_charset::both ? detail::base64_mixed_digits
        : charset == base64_decode_charset::url_safe              ? detail::base64_url_digits
                                                                  : detail::base64_digits;
    std::size_t out = 0;
    std::size_t in = 0;
    for (; data.size() - in >= 4; in += 4) {
        const auto first = value_of(data[in]);
        const auto second = value_of(data[in + 1]);
        const auto third = value_of(data[in + 2]);
        const auto fourth = value_of(data[in + 3]);
        if ((first | second | third | fourth) < 0) {
            return std::nullopt;
        }
        output[out++] = static_cast<std::byte>((first << 2) | (second >> 4));
        output[out++] = static_cast<std::byte>((second << 4) | (third >> 2));
        output[out++] = static_cast<std::byte>((third << 6) | fourth);
    }
    if (remainder == 0) {
        return out;
    }
    const auto first = value_of(data[in]);
    const auto second = value_of(data[in + 1]);
    const auto third = remainder == 3 ? value_of(data[in + 2]) : 0;
    if ((first | second | third) < 0 || (remainder == 2 && (second & 0x0F) != 0) || (remainder == 3 && (third & 0x03) != 0)) {
        return std::nullopt;
    }
    output[out++] = static_cast<std::byte>((first << 2) | (second >> 4));
    if (remainder == 3) {
        output[out++] = static_cast<std::byte>((second << 4) | (third >> 2));
    }
    return out;
}

}  // namespace ruvia
