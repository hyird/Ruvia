#include "ruvia/json_codec.h"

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

namespace ruvia::detail {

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
    const auto consume_significand = [&] {
        const auto begin = index;
        while (index < text.size() && is_digit(text[index])) {
            token.nonzero_significand_ = token.nonzero_significand_ || text[index] != '0';
            ++index;
        }
        return index != begin;
    };

    if constexpr (grammar == decimal_grammar::json) {
        if (index < text.size() && text[index] == '0') {
            ++index;
            if (index < text.size() && is_digit(text[index])) {
                return {};
            }
        } else if (!consume_significand()) {
            return {};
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
        const auto exponent_begin = index;
        while (index < text.size() && is_digit(text[index])) {
            ++index;
        }
        if (index == exponent_begin) {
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

}  // namespace ruvia::detail

namespace ruvia {

void skip_json_whitespace(std::string_view& input) noexcept {
    if (!input.empty() && static_cast<unsigned char>(input.front()) > 0x20U) {
        return;
    }
    std::size_t i = 0;
    while (i < input.size()) {
        const auto c = static_cast<unsigned char>(input[i]);
        if (c > 0x20U || (c != ' ' && c != '\t' && c != '\r' && c != '\n')) {
            break;
        }
        ++i;
    }
    input.remove_prefix(i);
}

bool consume_json_char(std::string_view& input, char expected) noexcept {
    return consume_json_literal(input, {&expected, 1});
}

bool consume_json_literal(std::string_view& input, std::string_view literal) noexcept {
    auto remaining = input;
    skip_json_whitespace(remaining);
    if (!remaining.starts_with(literal)) {
        return false;
    }
    input = remaining.substr(literal.size());
    return true;
}

std::size_t find_json_string_token_byte(std::string_view input, std::size_t offset) noexcept {
    if (offset >= input.size()) {
        return std::string_view::npos;
    }

#if defined(RUVIA_JSON_SCAN_SSE2)
    if (offset + 16 <= input.size()) {
        const auto quote = _mm_set1_epi8('"');
        const auto backslash = _mm_set1_epi8('\\');
        const auto sign_bit = _mm_set1_epi8(static_cast<char>(-128));
        const auto control_limit = _mm_set1_epi8(static_cast<char>(-96));
        do {
            const auto bytes_value = _mm_loadu_si128(reinterpret_cast<const __m128i*>(input.data() + offset));
            const auto unsigned_bytes = _mm_xor_si128(bytes_value, sign_bit);
            auto special = _mm_or_si128(_mm_cmpeq_epi8(bytes_value, quote), _mm_cmpeq_epi8(bytes_value, backslash));
            special = _mm_or_si128(special, _mm_cmplt_epi8(unsigned_bytes, control_limit));
            const auto mask = static_cast<unsigned>(_mm_movemask_epi8(special)) | static_cast<unsigned>(_mm_movemask_epi8(bytes_value));
            if (mask != 0) {
                return offset + std::countr_zero(mask);
            }
            offset += 16;
        } while (offset + 16 <= input.size());
    }
#elif defined(RUVIA_JSON_SCAN_NEON)
    if (offset + 16 <= input.size()) {
        const auto quote = vdupq_n_u8(static_cast<std::uint8_t>('"'));
        const auto backslash = vdupq_n_u8(static_cast<std::uint8_t>('\\'));
        const auto control_limit = vdupq_n_u8(0x20);
        const auto high_bit_limit = vdupq_n_u8(0x80);
        do {
            const auto bytes_value = vld1q_u8(reinterpret_cast<const std::uint8_t*>(input.data() + offset));
            auto special = vorrq_u8(vceqq_u8(bytes_value, quote), vceqq_u8(bytes_value, backslash));
            special = vorrq_u8(special, vcltq_u8(bytes_value, control_limit));
            special = vorrq_u8(special, vcgeq_u8(bytes_value, high_bit_limit));
            const uint8x8_t narrowed = vshrn_n_u16(vreinterpretq_u16_u8(special), 4);
            const std::uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(narrowed), 0);
            if (mask != 0) {
                return offset + (static_cast<std::size_t>(std::countr_zero(mask)) >> 2);
            }
            offset += 16;
        } while (offset + 16 <= input.size());
    }
#endif

    if constexpr (std::endian::native == std::endian::little) {
        while (offset + 8 <= input.size()) {
            std::uint64_t word = 0;
            std::memcpy(&word, input.data() + offset, 8);
            constexpr std::uint64_t ones = 0x0101010101010101ULL;
            constexpr std::uint64_t high_bits = 0x8080808080808080ULL;
            const std::uint64_t quotes = word ^ (ones * static_cast<unsigned char>('"'));
            const std::uint64_t slashes = word ^ (ones * static_cast<unsigned char>('\\'));
            const std::uint64_t hits = (word | ~((word | high_bits) - (ones * 0x20U)) | ((quotes - ones) & ~quotes) | ((slashes - ones) & ~slashes)) & high_bits;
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
    value = 0;
    for (std::size_t i = 0; i < 4; ++i) {
        const auto hex = decode_hex_nibble(input[i]);
        if (hex < 0) {
            return false;
        }
        value = (value << 4) | static_cast<std::uint32_t>(hex);
    }
    return true;
}

namespace detail {

std::optional<json_string_token> parse_json_string_impl(std::string_view& input, std::string* decoded, bool (*consume_escaped_bytes)(void*, std::size_t), void* context, std::optional<std::string>* deferred) {
    auto remaining = input;
    skip_json_whitespace(remaining);
    if (remaining.empty() || remaining.front() != '"') {
        return std::nullopt;
    }
    remaining.remove_prefix(1);
    const auto first_special = find_json_string_token_byte(remaining, 0);
    if (first_special == std::string_view::npos) {
        return std::nullopt;
    }
    if (remaining[first_special] == '"') {
        const json_string_token token(remaining.substr(0, first_special), json_string_encoding::literal);
        remaining.remove_prefix(first_special + 1);
        input = remaining;
        return token;
    }

    auto encoding = json_string_encoding::literal;
    std::size_t decoded_until = 0;
    for (std::size_t i = first_special; i < remaining.size();) {
        if (i != first_special) {
            i = find_json_string_token_byte(remaining, i);
            if (i == std::string_view::npos) {
                return std::nullopt;
            }
        }
        const char c = remaining[i];
        if (c == '\\') {
            if (encoding == json_string_encoding::literal && decoded != nullptr) {
                // The returned raw token and remaining cursor must still borrow input.
                if (json_text_aliases_string(input, *decoded)) {
                    throw std::invalid_argument("escaped JSON input overlaps its decoding scratch");
                }
                decoded->clear();
            }
            encoding = json_string_encoding::escaped;
            if (i + 1 >= remaining.size()) {
                return std::nullopt;
            }
            std::uint32_t code_point = 0;
            std::size_t escape_length = 2;
            switch (const char escape = remaining[i + 1]) {
                case '"':
                case '\\':
                case '/':
                    code_point = static_cast<unsigned char>(escape);
                    break;
                case 'b':
                    code_point = '\b';
                    break;
                case 'f':
                    code_point = '\f';
                    break;
                case 'n':
                    code_point = '\n';
                    break;
                case 'r':
                    code_point = '\r';
                    break;
                case 't':
                    code_point = '\t';
                    break;
                case 'u': {
                    if (i + 5 >= remaining.size() || !read_json_hex4(remaining.substr(i + 2), code_point)) {
                        return std::nullopt;
                    }
                    escape_length = 6;
                    if (is_json_high_surrogate(code_point)) {
                        std::uint32_t low = 0;
                        if (i + 11 >= remaining.size() || remaining[i + 6] != '\\' || remaining[i + 7] != 'u' || !read_json_hex4(remaining.substr(i + 8), low) || !is_json_low_surrogate(low)) {
                            return std::nullopt;
                        }
                        code_point = 0x10000 + (((code_point - 0xD800) << 10) | (low - 0xDC00));
                        escape_length = 12;
                    } else if (is_json_low_surrogate(code_point)) {
                        return std::nullopt;
                    }
                    break;
                }
                default:
                    return std::nullopt;
            }
            const auto next_until = i + escape_length;
            if (decoded != nullptr || deferred != nullptr) {
                if (consume_escaped_bytes != nullptr && !consume_escaped_bytes(context, next_until - decoded_until)) {
                    return std::nullopt;
                }
                if (decoded == nullptr) {
                    // Literal keys never need scratch, even when the STL
                    // allocates a debug iterator proxy for an empty string.
                    if (!*deferred) {
                        deferred->emplace(std::string_view{});
                    }
                    decoded = &**deferred;
                    decoded->clear();
                }
                decoded->append(remaining.data() + decoded_until, i - decoded_until);
                append_json_utf8(*decoded, code_point);
            }
            i = next_until;
            decoded_until = i;
            continue;
        }
        const auto uc = static_cast<unsigned char>(c);
        if (uc < 0x20) {
            return std::nullopt;
        }
        if (c == '"') {
            if (encoding == json_string_encoding::escaped && decoded != nullptr) {
                if (consume_escaped_bytes != nullptr && !consume_escaped_bytes(context, i - decoded_until)) {
                    return std::nullopt;
                }
                decoded->append(remaining.data() + decoded_until, i - decoded_until);
            }
            const json_string_token token(remaining.substr(0, i), encoding);
            remaining.remove_prefix(i + 1);
            input = remaining;
            return token;
        }
        if (uc >= 0x80) {
            const auto sequence = ::ruvia::scan_utf8_sequence(remaining, i);
            if (!sequence.well_formed_) {
                return std::nullopt;
            }
            i += sequence.length_;
            continue;
        }
        ++i;
    }

    return std::nullopt;
}

std::optional<std::string_view> try_consume_json_literal_string(std::string_view& input) noexcept {
    auto remaining = input;
    skip_json_whitespace(remaining);
    if (remaining.empty() || remaining.front() != '"') {
        return std::nullopt;
    }
    const auto end = find_json_string_token_byte(remaining, 1);
    if (end == std::string_view::npos || remaining[end] != '"') {
        return std::nullopt;
    }
    const auto literal = remaining.substr(1, end - 1);
    input = remaining.substr(end + 1);
    return literal;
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
            consumed = parse_json_string_impl(remaining, nullptr, nullptr, nullptr).has_value();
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

}  // namespace detail

std::optional<json_string_token> parse_json_string(std::string_view& input, std::string* decoded) {
    return detail::parse_json_string_impl(input, decoded, nullptr, nullptr);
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
