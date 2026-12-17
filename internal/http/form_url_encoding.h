#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "ruvia/url_encoding.h"

namespace ruvia::detail {

// In permissive form mode a malformed '%' is literal, not a reason to
// allocate decode storage. Strict form must instead stop and reject it.
[[nodiscard]] inline std::size_t form_literal_prefix(std::string_view input, url_decode_mode mode) noexcept {
    constexpr std::uint64_t ones = 0x0101010101010101ULL;
    constexpr std::uint64_t highs = 0x8080808080808080ULL;
    std::size_t first = 0;
    while (input.size() - first >= 8) {
        std::uint64_t word = 0;
        std::memcpy(&word, input.data() + first, 8);
        const auto pct = word ^ (ones * 0x25U);
        const auto plus = word ^ (ones * 0x2bU);
        if ((((pct - ones) & ~pct) | ((plus - ones) & ~plus)) & highs) {
            break;
        }
        first += 8;
    }
    for (; first < input.size(); ++first) {
        const char c = input[first];
        if (c == '+' || (c == '%' && (mode == url_decode_mode::strict_form || decode_percent_byte(input, first)))) {
            break;
        }
    }
    return first;
}

}  // namespace ruvia::detail
