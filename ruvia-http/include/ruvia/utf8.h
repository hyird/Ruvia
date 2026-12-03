#pragma once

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

// Requires i < input.size(). Classifies the UTF-8 sequence beginning at
// input[i] under the Unicode 3.9 Table 3-7 constraints: single-byte ASCII
// (< 0x80) returns {1, true}; multi-byte sequences reject overlong forms
// (C0/C1, E0 80-9F, F0 80-8F), UTF-16 surrogate code points (ED A0-BF), values
// above U+10FFFF (F4 90-.., F5+), and stray or truncated continuation bytes.
// The single owner of UTF-8 well-formedness: WebSocket text and close reasons,
// SSE fields, JSON parsing (rejects), JSON writing (one U+FFFD per maximal
// subpart), compile-time model wire names, JWT names and MariaDB identifier
// character counts.
[[nodiscard]] constexpr utf8_sequence scan_utf8_sequence(std::string_view input, std::size_t i) noexcept {
    const auto lead = static_cast<unsigned char>(input[i]);
    if (lead < 0x80) {
        return {1, true};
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
        return {1, false};  // 0x80-0xC1 (bare continuation / overlong lead) or 0xF5-0xFF
    }
    for (std::size_t k = 1; k <= trail; ++k) {
        if (i + k >= input.size()) {
            return {k, false};
        }
        const auto byte = static_cast<unsigned char>(input[i + k]);
        if (byte < low || byte > high) {
            return {k, false};
        }
        low = 0x80;
        high = 0xBF;
    }
    return {trail + 1, true};
}

namespace detail {

[[nodiscard]] constexpr std::size_t advance_ascii_utf8(std::string_view input, std::size_t i, std::size_t limit) noexcept {
    if (!std::is_constant_evaluated()) {
        constexpr std::uint64_t high_bits = 0x8080808080808080ULL;
        while (limit - i >= sizeof(std::uint64_t)) {
            std::uint64_t word = 0;
            std::memcpy(&word, input.data() + i, sizeof(word));
            if ((word & high_bits) != 0) {
                break;
            }
            i += sizeof(word);
        }
    }
    while (i < limit && static_cast<unsigned char>(input[i]) < 0x80) {
        ++i;
    }
    return i;
}

}  // namespace detail

[[nodiscard]] constexpr bool is_valid_utf8(std::string_view value) noexcept {
    for (std::size_t i = 0; i < value.size();) {
        i = detail::advance_ascii_utf8(value, i, value.size());
        if (i == value.size()) {
            break;
        }
        const auto sequence = scan_utf8_sequence(value, i);
        if (!sequence.well_formed_) {
            return false;
        }
        i += sequence.length_;
    }
    return true;
}

// Counts Unicode scalar values (each ill-formed maximal subpart counts as one
// U+FFFD replacement scalar value, matching append_json_string).
[[nodiscard]] constexpr std::size_t utf8_codepoint_count(std::string_view value) noexcept {
    std::size_t count = 0;
    for (std::size_t i = 0; i < value.size();) {
        const auto next_ascii_end = detail::advance_ascii_utf8(value, i, value.size());
        count += next_ascii_end - i;
        i = next_ascii_end;
        if (i == value.size()) {
            break;
        }
        ++count;
        i += scan_utf8_sequence(value, i).length_;
    }
    return count;
}

// Longest well-formed code-point prefix of at most max_bytes bytes. Stops at
// the first malformed sequence or a code point cut by the byte limit.
// The returned view borrows text; owning-string temporaries are rejected.
[[nodiscard]] constexpr std::string_view utf8_prefix(borrowed_text text RUVIA_LIFETIMEBOUND, std::size_t max_bytes) noexcept {
    const auto input = text.view();
    const auto limit = max_bytes < input.size() ? max_bytes : input.size();
    std::size_t size = 0;
    while (size < limit) {
        size = detail::advance_ascii_utf8(input, size, limit);
        if (size == limit) {
            break;
        }
        const auto sequence = scan_utf8_sequence(input.substr(0, limit), size);
        if (!sequence.well_formed_) {
            break;
        }
        size += sequence.length_;
    }
    return input.substr(0, size);
}

}  // namespace ruvia
