#include "ruvia/json_codec.h"

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/byte_view.h"
#include "ruvia/utf8.h"

#if defined(__SSE2__) || defined(_M_X64) || (defined(_M_IX86_FP) && _M_IX86_FP >= 2)
#include <emmintrin.h>
#define RUVIA_JSON_SCAN_SSE2 1
#elif defined(__aarch64__) && defined(__ARM_NEON)
#include <arm_neon.h>
#define RUVIA_JSON_SCAN_NEON 1
#endif

#ifdef RUVIA_AVX2_DISPATCH
#include "ruvia/detail/x86_features.h"
#endif

namespace ruvia::detail {

#ifdef RUVIA_AVX2_DISPATCH
[[nodiscard]] std::size_t find_json_token_avx2(std::string_view input, std::size_t offset) noexcept;
#endif

namespace {

enum class decimal_grammar : bool {
    json,
    form,
};

template <decimal_grammar grammar>
json_number_token scan_number(std::string_view text) noexcept {
    json_number_token token;
    std::size_t index = text.starts_with('-') ? 1 : 0;
    const auto is_digit = [](char c) noexcept {
        return c >= '0' && c <= '9';
    };
    const auto consume_digits = [&] {
        const auto begin = index;
        while (index < text.size() && is_digit(text[index])) {
            ++index;
        }
        return index != begin;
    };
    const auto consume_significand = [&] {
        const auto begin = index;
        while (index < text.size() && text[index] == '0') {
            ++index;
        }
        if (consume_digits()) {
            token.nonzero_significand_ = true;
        }
        return index != begin;
    };

    if constexpr (grammar == decimal_grammar::json) {
        if (index < text.size() && text[index] == '0') {
            ++index;
            if (index < text.size() && is_digit(text[index])) {
                return {};
            }
        } else {
            // RFC 8259 §6: any other integer part starts with a nonzero digit.
            if (!consume_digits()) {
                return {};
            }
            token.nonzero_significand_ = true;
        }
    } else if (!consume_significand() && (index == text.size() || text[index] != '.')) {
        return {};
    }

    if (index < text.size() && text[index] == '.') {
        ++index;
        if (!consume_significand()) {
            return {};
        }
    }
    if (index < text.size() && (text[index] == 'e' || text[index] == 'E')) {
        ++index;
        if (index < text.size() && (text[index] == '+' || text[index] == '-')) {
            ++index;
        }
        if (!consume_digits()) {
            return {};
        }
    }
    token.length_ = index;
    return token;
}

[[nodiscard]] bool json_text_aliases_string(std::string_view text, const std::string& storage) noexcept {
    if (text.empty()) {
        return false;
    }
    const std::string_view owned(storage.data(), storage.size() + 1);
    return address_within_range(text.data(), owned.data(), owned.size()) || address_within_range(owned.data(), text.data(), text.size());
}

}  // namespace

bool scan_decimal_number(std::string_view text, bool& saw_non_zero) noexcept {
    const auto token = scan_number<decimal_grammar::form>(text);
    saw_non_zero = token.nonzero_significand_;
    return token.length_ != 0 && token.length_ == text.size();
}

std::size_t json_whitespace_prefix(std::string_view input) noexcept {
    std::size_t i = 0;
    while (i < input.size()) {
        const auto c = static_cast<unsigned char>(input[i]);
        if (c > 0x20U || (c != ' ' && c != '\t' && c != '\r' && c != '\n')) {
            break;
        }
        ++i;
    }
    return i;
}

}  // namespace ruvia::detail

namespace ruvia {

std::size_t find_json_string_token_byte(std::string_view input, std::size_t offset) noexcept {
    if (offset >= input.size()) {
        return std::string_view::npos;
    }

#if defined(RUVIA_JSON_SCAN_SSE2)
    const auto token_mask = [](const char* data) noexcept {
        __m128i bytes_value;
        std::memcpy(&bytes_value, data, sizeof(bytes_value));
        const auto quote = _mm_cmpeq_epi8(bytes_value, _mm_set1_epi8('"'));
        const auto backslash = _mm_cmpeq_epi8(bytes_value, _mm_set1_epi8('\\'));
        // Signed bytes below SP include controls and all non-ASCII bytes.
        const auto special = _mm_cmplt_epi8(bytes_value, _mm_set1_epi8(' '));
        return static_cast<unsigned>(_mm_movemask_epi8(_mm_or_si128(special, _mm_or_si128(quote, backslash))));
    };
#ifdef RUVIA_AVX2_DISPATCH
    // The rest of the document can be large even for a short key.
    // Check the first block before paying for ISA dispatch.
    if (input.size() - offset >= 160) {
        if (const auto mask = token_mask(input.data() + offset); mask != 0) {
            return offset + static_cast<std::size_t>(std::countr_zero(mask));
        }
        offset += 16;
        if (detail::has_avx2()) {
            return detail::find_json_token_avx2(input, offset);
        }
    }
#endif
    if (input.size() - offset >= 32) {
        const auto last = input.size() - 32;
        do {
            const auto* data = input.data() + offset;
            if (const auto mask = token_mask(data); mask != 0) {
                return offset + static_cast<std::size_t>(std::countr_zero(mask));
            }
            if (const auto mask = token_mask(data + 16); mask != 0) {
                return offset + 16 + static_cast<std::size_t>(std::countr_zero(mask));
            }
            offset += 32;
        } while (offset <= last);
    }
    if (input.size() - offset >= 16) {
        if (const auto mask = token_mask(input.data() + offset); mask != 0) {
            return offset + static_cast<std::size_t>(std::countr_zero(mask));
        }
        offset += 16;
    }
#elif defined(RUVIA_JSON_SCAN_NEON)
    if (input.size() - offset >= 16) {
        const auto last = input.size() - 16;
        const auto quote = vdupq_n_u8(static_cast<std::uint8_t>('"'));
        const auto backslash = vdupq_n_u8(static_cast<std::uint8_t>('\\'));
        const auto space = vdupq_n_s8(' ');
        do {
            const auto bytes_value = vld1q_u8(reinterpret_cast<const std::uint8_t*>(input.data() + offset));
            auto special = vorrq_u8(vceqq_u8(bytes_value, quote), vceqq_u8(bytes_value, backslash));
            special = vorrq_u8(special, vcltq_s8(vreinterpretq_s8_u8(bytes_value), space));
            const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(special), 4);
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
            if (mask != 0) {
                return offset + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2);
            }
            offset += 16;
        } while (offset <= last);
    }
#endif

    if constexpr (std::endian::native == std::endian::little) {
        while (input.size() - offset >= 8) {
            std::uint64_t word = 0;
            std::memcpy(&word, input.data() + offset, 8);
            constexpr std::uint64_t ones = 0x0101010101010101ULL;
            constexpr std::uint64_t high_bits = 0x8080808080808080ULL;
            const std::uint64_t quotes = word ^ (ones * static_cast<unsigned char>('"'));
            const std::uint64_t slashes = word ^ (ones * static_cast<unsigned char>('\\'));
            const std::uint64_t hits = (word | (word - ones * 0x20U) | ((quotes - ones) & ~quotes) | ((slashes - ones) & ~slashes)) & high_bits;
            if (hits != 0) {
                return offset + (static_cast<std::size_t>(std::countr_zero(hits)) >> 3);
            }
            offset += 8;
        }
    }

    for (; offset < input.size(); ++offset) {
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte == '"' || byte == '\\' || byte < 0x20 || byte >= 0x80) {
            return offset;
        }
    }
    return std::string_view::npos;
}

bool read_json_hex4(std::string_view input, std::uint32_t& value) noexcept {
    if (input.size() < 4) {
        return false;
    }
    static constexpr auto nibbles = [] {
        std::array<std::int8_t, 256> values{};
        for (std::size_t i = 0; i < values.size(); ++i) {
            values[i] = static_cast<std::int8_t>(decode_hex_nibble(static_cast<char>(i)));
        }
        return values;
    }();
    value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const auto hex = nibbles[static_cast<unsigned char>(input[i])];
        if (hex < 0) {
            return false;
        }
        value = (value << 4) | static_cast<std::uint32_t>(hex);
    }
    return true;
}

namespace detail {
namespace {

struct json_escape final {
    std::uint32_t code_point_{0};
    std::uint32_t length_{0};  // Zero denotes a malformed or incomplete escape.

    [[nodiscard]] std::uint32_t overhead() const noexcept {
        const auto width = 1U + static_cast<unsigned>(code_point_ > 0x7F) + static_cast<unsigned>(code_point_ > 0x7FF) + static_cast<unsigned>(code_point_ > 0xFFFF);
        return length_ - width;
    }
};

// Input starts at the backslash. A surrogate pair is one scalar and one charge.
[[nodiscard]] json_escape read_json_escape(std::string_view input) noexcept {
    if (input.size() < 2) {
        return {};
    }
    switch (const char escape = input[1]) {
        case '"':
        case '\\':
        case '/':
            return json_escape{static_cast<unsigned char>(escape), 2};
        case 'b':
            return json_escape{'\b', 2};
        case 'f':
            return json_escape{'\f', 2};
        case 'n':
            return json_escape{'\n', 2};
        case 'r':
            return json_escape{'\r', 2};
        case 't':
            return json_escape{'\t', 2};
        case 'u':
            break;
        default:
            return {};
    }
    std::uint32_t code_point = 0;
    if (!read_json_hex4(input.substr(2), code_point) || is_json_low_surrogate(code_point)) {
        return {};
    }
    if (!is_json_high_surrogate(code_point)) {
        return json_escape{code_point, 6};
    }
    std::uint32_t low = 0;
    if (!input.substr(6).starts_with("\\u") || !read_json_hex4(input.substr(8), low) || !is_json_low_surrogate(low)) {
        return {};
    }
    return json_escape{0x10000U + (((code_point - 0xD800U) << 10) | (low - 0xDC00U)), 12};
}

}  // namespace

// Indexed text is already well-formed. Only backslashes need interpretation;
// neither quotes nor literal UTF-8 need another lexical scan.
std::string decode_json_escapes(std::string_view raw, std::size_t decoded_size) {
    std::string decoded;
    decoded.reserve(decoded_size);
    while (!raw.empty()) {
        if (raw.front() != '\\') {
            const auto slash = raw.find('\\');
            decoded.append(raw.substr(0, slash));
            if (slash == std::string_view::npos) {
                break;
            }
            raw.remove_prefix(slash);
        }
        const auto escape = read_json_escape(raw);
        append_json_utf8(decoded, escape.code_point_);
        raw.remove_prefix(escape.length_);
    }
    return decoded;
}

std::optional<json_string_token> parse_json_string_impl(std::string_view& input, std::string* scratch, json_string_output prepare) {
    auto remaining = input;
    skip_json_whitespace(remaining);
    if (remaining.empty() || remaining.front() != '"') {
        return std::nullopt;
    }
    remaining.remove_prefix(1);
    auto i = find_json_string_token_byte(remaining, 0);
    if (i == std::string_view::npos) {
        return std::nullopt;
    }
    const auto commit = [&input, &remaining](std::size_t end, std::size_t overhead) {
        const json_string_token token(remaining.substr(0, end), overhead);
        remaining.remove_prefix(end + 1);
        input = remaining;
        return token;
    };
    if (remaining[i] == '"') {
        return commit(i, 0);
    }

    std::size_t overhead = 0;
    std::size_t decoded_until = 0;
    auto* decoded = scratch;
    do {
        if (remaining[i] == '\\') {
            const bool first = decoded_until == 0;
            if (first && scratch != nullptr) {
                // The returned raw token and remaining cursor must still borrow input.
                if (json_text_aliases_string(input, *scratch)) {
                    throw std::invalid_argument("escaped JSON input overlaps its decoding scratch");
                }
                scratch->clear();
            }
            const auto escape = read_json_escape(remaining.substr(i));
            if (escape.length_ == 0) {
                return std::nullopt;
            }
            overhead += escape.overhead();
            const auto next_until = i + escape.length_;
            if (prepare) {
                decoded = prepare(next_until - decoded_until, first);
                if (decoded == nullptr) {
                    return std::nullopt;
                }
            }
            if (decoded != nullptr) {
                // A long literal prefix and its first escape share one allocation.
                if (first && decoded->empty() && i > decoded->capacity()) {
                    decoded->reserve(next_until);
                }
                if (i != decoded_until) {
                    decoded->append(remaining.data() + decoded_until, i - decoded_until);
                }
                append_json_utf8(*decoded, escape.code_point_);
            }
            i = next_until;
            decoded_until = i;
            // Consecutive escapes have no literal run to scan.
            if (i < remaining.size() && (remaining[i] == '\\' || remaining[i] == '"')) {
                continue;
            }
        } else if (static_cast<unsigned char>(remaining[i]) >= 0x80) {
            // Do not restart the ASCII scanner between adjacent UTF-8 sequences.
            do {
                const auto sequence = ::ruvia::scan_utf8_sequence(remaining, i);
                if (!sequence.well_formed_) {
                    return std::nullopt;
                }
                i += sequence.length_;
            } while (i < remaining.size() && static_cast<unsigned char>(remaining[i]) >= 0x80);
        } else {
            return std::nullopt;
        }
        i = find_json_string_token_byte(remaining, i);
        if (i == std::string_view::npos) {
            return std::nullopt;
        }
    } while (remaining[i] != '"');

    if (decoded_until != 0 && decoded != nullptr) {
        if (prepare && !prepare(i - decoded_until, false)) {
            return std::nullopt;
        }
        decoded->append(remaining.data() + decoded_until, i - decoded_until);
    }
    return commit(i, overhead);
}

bool skip_json_array_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, bool (*consume_token)(void*) noexcept, void* context) noexcept {
    return consume_json_array_elements(input, depth, [depth, consume_element, consume_token, context](std::string_view& element) noexcept {
        return (consume_element == nullptr || consume_element(context)) && skip_json_value_impl(element, depth + 1, consume_element, consume_token, context);
    });
}

bool skip_json_object_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, bool (*consume_token)(void*) noexcept, void* context) noexcept {
    return consume_json_object_members(input, depth, nullptr, [depth, consume_element, consume_token, context](const json_string_token&, std::string_view& value) noexcept {
        if (consume_token != nullptr && !consume_token(context)) {
            return false;
        }
        return skip_json_value_impl(value, depth + 1, consume_element, consume_token, context);
    });
}

bool skip_json_value_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, bool (*consume_token)(void*) noexcept, void* context) noexcept {
    if (depth > max_json_depth) {
        return false;
    }
    // Charge attempted work, but publish the cursor only for a complete value.
    auto remaining = input;
    skip_json_whitespace(remaining);
    if (remaining.empty() || (consume_token != nullptr && !consume_token(context))) {
        return false;
    }

    bool consumed = false;
    switch (remaining.front()) {
        case '"':
            consumed = parse_json_string_impl(remaining, nullptr).has_value();
            break;
        case '{':
            consumed = skip_json_object_impl(remaining, depth, consume_element, consume_token, context);
            break;
        case '[':
            consumed = skip_json_array_impl(remaining, depth, consume_element, consume_token, context);
            break;
        case 't':
            consumed = consume_json_literal(remaining, "true");
            break;
        case 'f':
            consumed = consume_json_literal(remaining, "false");
            break;
        case 'n':
            consumed = consume_json_literal(remaining, "null");
            break;
        default:
            consumed = skip_json_number_token(remaining);
    }
    if (consumed) {
        input = remaining;
    }
    return consumed;
}

std::string_view validated_raw_json(std::string_view raw) {
    auto cursor = raw;
    skip_json_whitespace(cursor);
    const auto start = cursor;
    if (!skip_json_value(cursor, 0)) {
        throw std::invalid_argument("raw JSON model field does not contain valid JSON");
    }
    const auto token = start.substr(0, start.size() - cursor.size());
    skip_json_whitespace(cursor);
    if (!cursor.empty()) {
        throw std::invalid_argument("raw JSON model field contains trailing JSON tokens");
    }
    return token;
}

}  // namespace detail

std::optional<json_string_token> parse_json_string(std::string_view& input, std::string* decoded) {
    return detail::parse_json_string_impl(input, decoded);
}

json_number_token scan_json_number_token(std::string_view input) noexcept {
    return detail::scan_number<detail::decimal_grammar::json>(input);
}

bool skip_json_number_token(std::string_view& input) noexcept {
    const auto length = scan_json_number_token(input).length_;
    if (length == 0) {
        return false;
    }
    input.remove_prefix(length);
    return true;
}

bool skip_json_value(std::string_view& input, std::size_t depth) noexcept {
    return detail::skip_json_value_impl(input, depth, nullptr, nullptr, nullptr);
}

}  // namespace ruvia
