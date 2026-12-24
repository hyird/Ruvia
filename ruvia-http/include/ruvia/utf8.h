#pragma once

#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <type_traits>

#include "ruvia/borrowed_text.h"

namespace ruvia {

struct utf8_sequence final {
    // Bytes of the well-formed sequence, or of the maximal subpart (Unicode 3.9,
    // definition D93b) that precedes the first ill-formed byte; always >= 1.
    std::size_t length_;
    bool well_formed_;
};

namespace detail {

// Consume one well-formed sequence or one ill-formed maximal subpart.
[[nodiscard]] constexpr bool advance_utf8_sequence(std::string_view input, std::size_t& i) noexcept {
    const auto lead = static_cast<unsigned char>(input[i++]);
    if (lead < 0x80) {
        return true;
    }
    std::size_t trail = 0;
    unsigned char low = 0x80;
    unsigned char high = 0xBF;
    if (lead >= 0xC2 && lead <= 0xDF) {
        trail = 1;
    } else if (lead >= 0xE0 && lead <= 0xEF) {
        trail = 2;
        low = lead == 0xE0 ? 0xA0 : 0x80;
        high = lead == 0xED ? 0x9F : 0xBF;
    } else if (lead >= 0xF0 && lead <= 0xF4) {
        trail = 3;
        low = lead == 0xF0 ? 0x90 : 0x80;
        high = lead == 0xF4 ? 0x8F : 0xBF;
    } else {
        return false;  // 0x80-0xC1 (bare continuation / overlong lead) or 0xF5-0xFF
    }
    for (std::size_t k = 0; k < trail; ++k) {
        if (i == input.size()) {
            return false;
        }
        const auto byte = static_cast<unsigned char>(input[i]);
        if (byte < low || byte > high) {
            return false;
        }
        ++i;
        low = 0x80;
        high = 0xBF;
    }
    return true;
}

inline constexpr std::uint64_t utf8_high_bits = 0x8080808080808080ULL;

[[nodiscard]] inline std::uint64_t load_utf8_word(const char* data) noexcept {
    std::uint64_t word;
    std::memcpy(&word, data, sizeof(word));
    return word;
}

[[nodiscard]] inline std::size_t advance_ascii_blocks(std::string_view input, std::size_t i, std::size_t limit) noexcept {
    while (limit - i >= 32) {
        const auto* p = input.data() + i;
        const auto words = load_utf8_word(p) | load_utf8_word(p + 8) | load_utf8_word(p + 16) | load_utf8_word(p + 24);
        if ((words & utf8_high_bits) != 0) {
            break;
        }
        i += 32;
    }
    return i;
}

[[nodiscard]] constexpr std::size_t advance_ascii_utf8(std::string_view input, std::size_t i, std::size_t limit) noexcept {
    if (!std::is_constant_evaluated()) {
        i = advance_ascii_blocks(input, i, limit);
        while (limit - i >= 8) {
            const auto high = load_utf8_word(input.data() + i) & utf8_high_bits;
            if (high != 0) {
                if constexpr (std::endian::native == std::endian::little) {
                    return i + static_cast<std::size_t>(std::countr_zero(high) / 8);
                }
                break;
            }
            i += 8;
        }
    }
    while (i < limit && static_cast<unsigned char>(input[i]) < 0x80) {
        ++i;
    }
    return i;
}

[[nodiscard]] std::size_t scan_utf8_blocks(std::string_view input, bool count_codepoints) noexcept;

// Stop at the first invalid byte for validation/prefix queries. Counting
// instead advances by one maximal subpart per replacement character.
[[nodiscard]] constexpr std::size_t scan_utf8_scalar(std::string_view value, bool count_codepoints) noexcept {
    std::size_t count = 0;
    std::size_t i = 0;
    while (i < value.size()) {
        if (!std::is_constant_evaluated() && value.size() - i >= 8 && (load_utf8_word(value.data() + i) & utf8_high_bits) == 0) {
            i += 8;
            count += 8;
            continue;
        }
        auto next = i;
        if (!advance_utf8_sequence(value, next) && !count_codepoints) {
            return i;
        }
        ++count;
        i = next;
    }
    return count_codepoints ? count : i;
}

template <bool count_codepoints>
[[nodiscard]] constexpr std::size_t scan_utf8_text(std::string_view value) noexcept {
    std::size_t i = 0;
    if (!std::is_constant_evaluated() && value.size() >= 32) {
        i = advance_ascii_blocks(value, 0, value.size());
        if (value.size() - i >= 32) {
            return i + scan_utf8_blocks(value.substr(i), count_codepoints);
        }
    }
    return i + scan_utf8_scalar(value.substr(i), count_codepoints);
}

}  // namespace detail

// Requires i < input.size(). Classifies the UTF-8 sequence beginning at
// input[i] under the Unicode 3.9 Table 3-7 constraints: single-byte ASCII
// (< 0x80) returns {1, true}; multi-byte sequences reject overlong forms
// (C0/C1, E0 80-9F, F0 80-8F), UTF-16 surrogate code points (ED A0-BF), values
// above U+10FFFF (F4 90-.., F5+), and stray or truncated continuation bytes.
[[nodiscard]] constexpr utf8_sequence scan_utf8_sequence(std::string_view input, std::size_t i) noexcept {
    auto next = i;
    utf8_sequence result;
    result.well_formed_ = detail::advance_utf8_sequence(input, next);
    result.length_ = next - i;
    return result;
}

[[nodiscard]] constexpr bool is_valid_utf8(std::string_view value) noexcept {
    return detail::scan_utf8_text<false>(value) == value.size();
}

// Counts Unicode scalar values (each ill-formed maximal subpart counts as one
// U+FFFD replacement scalar value under Unicode 3.9 D93b).
[[nodiscard]] constexpr std::size_t utf8_codepoint_count(std::string_view value) noexcept {
    return detail::scan_utf8_text<true>(value);
}

// Longest well-formed code-point prefix of at most max_bytes bytes. Stops at
// the first malformed sequence or a code point cut by the byte limit.
// The returned view borrows text; owning-string temporaries are rejected.
[[nodiscard]] constexpr std::string_view utf8_prefix(borrowed_text text RUVIA_LIFETIMEBOUND, std::size_t max_bytes) noexcept {
    const auto input = text.view().substr(0, max_bytes);
    return input.substr(0, detail::scan_utf8_text<false>(input));
}

}  // namespace ruvia
