#pragma once

#include <algorithm>
#include <charconv>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include "ruvia/binary_text_encoding.h"
#include "ruvia/utf8.h"

namespace ruvia {

class json_string_token;

namespace detail {

[[nodiscard]] bool scan_decimal_number(std::string_view text, bool& saw_non_zero) noexcept;

template <std::floating_point t_type>
    requires std::same_as<t_type, std::remove_cv_t<t_type>>
[[nodiscard]] std::optional<t_type> convert_decimal_number(std::string_view validated, bool nonzero_significand) noexcept {
    if (!nonzero_significand) {
        return validated.starts_with('-') ? -t_type{0} : t_type{0};
    }
    t_type value = 0;
    const auto* end = validated.data() + validated.size();
    const auto converted = std::from_chars(validated.data(), end, value, std::chars_format::general);
    if (converted.ec != std::errc{} || converted.ptr != end) {
        return std::nullopt;
    }
    return value;
}

template <std::floating_point t_type = double>
    requires std::same_as<t_type, std::remove_cv_t<t_type>>
[[nodiscard]] std::optional<t_type> parse_decimal_number(std::string_view text) noexcept {
    bool saw_non_zero = false;
    if (!scan_decimal_number(text, saw_non_zero)) {
        return std::nullopt;
    }
    return convert_decimal_number<t_type>(text, saw_non_zero);
}

[[nodiscard]] std::optional<json_string_token> parse_json_string_impl(std::string_view& input, std::string* decoded, bool (*consume_escaped_bytes)(void*, std::size_t), void* context);
[[nodiscard]] bool skip_json_array_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, void* context) noexcept;
[[nodiscard]] bool skip_json_object_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, void* context) noexcept;
[[nodiscard]] bool skip_json_value_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, void* context) noexcept;

}  // namespace detail

inline constexpr std::size_t max_json_depth = 64;

void skip_json_whitespace(std::string_view& input) noexcept;
[[nodiscard]] bool consume_json_char(std::string_view& input, char expected) noexcept;
[[nodiscard]] bool consume_json_literal(std::string_view& input, std::string_view literal) noexcept;
[[nodiscard]] std::size_t find_json_string_token_byte(std::string_view input, std::size_t offset) noexcept;

[[nodiscard]] constexpr std::size_t json_string_size_hint(std::string_view value) noexcept {
    return value.size() + 2;
}

[[nodiscard]] constexpr bool json_byte_needs_escape(unsigned char byte) noexcept {
    return byte < 0x20 || byte == '"' || byte == '\\';
}

[[nodiscard]] constexpr std::size_t json_escaped_byte_size(unsigned char byte) noexcept {
    switch (byte) {
        case '"':
        case '\\':
        case '\b':
        case '\f':
        case '\n':
        case '\r':
        case '\t':
            return 2;
        default:
            return 6;
    }
}

// Exact encoded byte size of append_json_string(output, value), including
// surrounding quotes, RFC 8259 escapes, and U+FFFD replacement bytes for each
// maximal ill-formed UTF-8 subpart (Unicode 3.9 D93b).
[[nodiscard]] constexpr std::size_t json_encoded_string_size(std::string_view value) noexcept {
    std::size_t size = value.size() + 2;
    std::size_t i = 0;
    if (!std::is_constant_evaluated()) {
        while ((i = find_json_string_token_byte(value, i)) != std::string_view::npos) {
            const auto byte = static_cast<unsigned char>(value[i]);
            if (byte >= 0x80) {
                const auto sequence = ::ruvia::scan_utf8_sequence(value, i);
                if (!sequence.well_formed_) {
                    size = size - sequence.length_ + 3;
                }
                i += sequence.length_;
                continue;
            }
            size += json_escaped_byte_size(byte) - 1;
            ++i;
        }
        return size;
    }
    while (i < value.size()) {
        const auto byte = static_cast<unsigned char>(value[i]);
        if (byte >= 0x80) {
            const auto sequence = ::ruvia::scan_utf8_sequence(value, i);
            if (!sequence.well_formed_) {
                size = size - sequence.length_ + 3;
            }
            i += sequence.length_;
            continue;
        }
        if (json_byte_needs_escape(byte)) {
            size += json_escaped_byte_size(byte) - 1;
        }
        ++i;
    }
    return size;
}

template <typename output_type>
constexpr void append_json_escape(output_type& output, unsigned char byte) {
    switch (byte) {
        case '"':
            output.append(std::string_view("\\\""));
            break;
        case '\\':
            output.append(std::string_view("\\\\"));
            break;
        case '\b':
            output.append(std::string_view("\\b"));
            break;
        case '\f':
            output.append(std::string_view("\\f"));
            break;
        case '\n':
            output.append(std::string_view("\\n"));
            break;
        case '\r':
            output.append(std::string_view("\\r"));
            break;
        case '\t':
            output.append(std::string_view("\\t"));
            break;
        default:
            output.append(std::string_view("\\u00"));
            output.push_back(lower_hex_digit(byte >> 4));
            output.push_back(lower_hex_digit(byte));
            break;
    }
}

// Escapes and appends a JSON string (RFC 8259 §7-8), substituting U+FFFD for
// each maximal ill-formed UTF-8 subpart (Unicode 3.9 D93b).
template <typename string_t_type>
inline void append_json_string(string_t_type& output, std::string_view value) {
    if constexpr (std::same_as<string_t_type, std::string>) {
        if (!value.empty() && !std::less<const char*>{}(value.data(), output.data()) && std::less_equal<const char*>{}(value.data(), output.data() + output.size())) {
            std::string staged;
            staged.reserve(value.size() + 2);
            append_json_string(staged, value);
            output.append(staged);
            return;
        }
    }
    constexpr std::string_view replacement_character = "\xEF\xBF\xBD";
    output.push_back('"');
    std::size_t chunk_begin = 0;
    std::size_t i = 0;
    while ((i = find_json_string_token_byte(value, i)) != std::string_view::npos) {
        const auto c = static_cast<unsigned char>(value[i]);
        if (c >= 0x80) {
            const auto sequence = ::ruvia::scan_utf8_sequence(value, i);
            if (!sequence.well_formed_) {
                if (i > chunk_begin) {
                    output.append(value.data() + chunk_begin, i - chunk_begin);
                }
                output.append(replacement_character.data(), replacement_character.size());
                chunk_begin = i + sequence.length_;
            }
            i += sequence.length_;
            continue;
        }
        if (i > chunk_begin) {
            output.append(value.data() + chunk_begin, i - chunk_begin);
        }
        append_json_escape(output, c);
        chunk_begin = i + 1;
        ++i;
    }
    if (chunk_begin < value.size()) {
        output.append(value.data() + chunk_begin, value.size() - chunk_begin);
    }
    output.push_back('"');
}

namespace detail {

template <typename output_type>
[[nodiscard]] constexpr bool append_unaliased_json_member_key(output_type& output, std::string_view name) {
    [[maybe_unused]] const auto initial_size = [&]() constexpr {
        if constexpr (requires { output.size(); }) {
            return output.size();
        } else {
            return std::size_t{0};
        }
    }();
    const auto fail = [&]() constexpr {
        if constexpr (requires { output.resize(initial_size); }) {
            output.resize(initial_size);
        }
        return false;
    };
    output.push_back(',');
    output.push_back('"');
    if (!std::is_constant_evaluated()) {
        std::size_t chunk_begin = 0;
        std::size_t i = 0;
        while ((i = find_json_string_token_byte(name, i)) != std::string_view::npos) {
            const auto byte = static_cast<unsigned char>(name[i]);
            if (byte >= 0x80) {
                const auto sequence = ::ruvia::scan_utf8_sequence(name, i);
                if (!sequence.well_formed_) {
                    return fail();
                }
                i += sequence.length_;
                continue;
            }
            if (i > chunk_begin) {
                output.append(name.substr(chunk_begin, i - chunk_begin));
            }
            append_json_escape(output, byte);
            chunk_begin = i + 1;
            ++i;
        }
        if (chunk_begin < name.size()) {
            output.append(name.substr(chunk_begin));
        }
    } else {
        for (std::size_t i = 0; i < name.size();) {
            const auto byte = static_cast<unsigned char>(name[i]);
            if (byte >= 0x80) {
                const auto sequence = ::ruvia::scan_utf8_sequence(name, i);
                if (!sequence.well_formed_) {
                    return fail();
                }
                output.append(name.substr(i, sequence.length_));
                i += sequence.length_;
                continue;
            }
            if (json_byte_needs_escape(byte)) {
                append_json_escape(output, byte);
            } else {
                output.push_back(name[i]);
            }
            ++i;
        }
    }
    output.push_back('"');
    output.push_back(':');
    return true;
}

}  // namespace detail

template <typename output_type>
[[nodiscard]] constexpr bool append_json_member_key(output_type& output, std::string_view name) {
    if constexpr (std::same_as<output_type, std::string>) {
        if (!name.empty() && (std::is_constant_evaluated() || detail::address_within_closed_range(name.data(), output.data(), output.size()))) {
            const std::string stable_name(name);
            return detail::append_unaliased_json_member_key(output, stable_name);
        }
    }
    return detail::append_unaliased_json_member_key(output, name);
}

[[nodiscard]] bool read_json_hex4(std::string_view input, std::uint32_t& value) noexcept;

[[nodiscard]] inline bool is_json_high_surrogate(std::uint32_t code_unit) noexcept {
    return code_unit >= 0xD800 && code_unit <= 0xDBFF;
}

[[nodiscard]] inline bool is_json_low_surrogate(std::uint32_t code_unit) noexcept {
    return code_unit >= 0xDC00 && code_unit <= 0xDFFF;
}

template <typename output_t_type>
void append_json_utf8(output_t_type& output, std::uint32_t code_point) {
    if (code_point <= 0x7F) {
        output.push_back(static_cast<char>(code_point));
    } else if (code_point <= 0x7FF) {
        output.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else if (code_point <= 0xFFFF) {
        output.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    } else {
        output.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
        output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
    }
}

enum class json_string_encoding : std::uint8_t {
    literal,
    escaped,
};

class json_string_token final {
public:
    [[nodiscard]] std::string_view raw() const noexcept {
        return raw_;
    }

    [[nodiscard]] json_string_encoding encoding() const noexcept {
        return encoding_;
    }

private:
    friend std::optional<json_string_token> detail::parse_json_string_impl(std::string_view& input, std::string* decoded, bool (*consume_escaped_bytes)(void*, std::size_t), void* context);
    json_string_token(std::string_view raw, json_string_encoding encoding) noexcept :
        raw_(raw),
        encoding_(encoding) {}

    std::string_view raw_;
    json_string_encoding encoding_;
};

template <typename escaped_budget_type>
[[nodiscard]] inline std::optional<json_string_token> parse_json_string(std::string_view& input, std::string* decoded, escaped_budget_type&& consume_escaped_bytes) {
    auto& budget_ref = consume_escaped_bytes;
    return detail::parse_json_string_impl(input, decoded, [](void* context, std::size_t bytes_value) -> bool {
        return static_cast<bool>((*static_cast<std::remove_reference_t<escaped_budget_type>*>(context))(bytes_value));
    }, const_cast<void*>(static_cast<const void*>(std::addressof(budget_ref))));
}

[[nodiscard]] std::optional<json_string_token> parse_json_string(std::string_view& input, std::string* decoded = nullptr);

namespace detail {

[[nodiscard]] std::optional<std::string_view> try_consume_json_literal_string(std::string_view& input) noexcept;

}  // namespace detail

[[nodiscard]] inline std::string_view json_string_text(const json_string_token& token, const std::string& decoded RUVIA_LIFETIMEBOUND) noexcept {
    return token.encoding() == json_string_encoding::literal ? token.raw() : std::string_view(decoded);
}
std::string_view json_string_text(const json_string_token&, std::string&&) = delete;
std::string_view json_string_text(const json_string_token&, const std::string&&) = delete;

struct json_number_token final {
    std::size_t length_{0};
    bool nonzero_significand_{false};
};

[[nodiscard]] json_number_token scan_json_number_token(std::string_view input) noexcept;
[[nodiscard]] bool skip_json_number_token(std::string_view& input) noexcept;

template <typename number_t_type>
[[nodiscard]] bool parse_json_number_value(std::string_view& input, number_t_type& value) {
    skip_json_whitespace(input);
    if constexpr (!std::is_floating_point_v<number_t_type>) {
        if (input.empty()) {
            return false;
        }
        std::size_t pos = 0;
        bool negative = false;
        if (input[0] == '-') {
            if constexpr (std::is_unsigned_v<number_t_type>) {
                return false;
            }
            negative = true;
            pos = 1;
            if (pos >= input.size()) {
                return false;
            }
        }
        const unsigned char first = static_cast<unsigned char>(input[pos]);
        if (first == '0') {
            ++pos;
            if (pos < input.size()) {
                const unsigned char next = static_cast<unsigned char>(input[pos]);
                if ((next >= '0' && next <= '9') || next == '.' || next == 'e' || next == 'E') {
                    return false;
                }
            }
            value = 0;
            input.remove_prefix(pos);
            return true;
        }
        if (first < '1' || first > '9') {
            return false;
        }
        std::uint64_t acc = static_cast<std::uint64_t>(first - '0');
        ++pos;
        const std::size_t fast_limit = (std::min)(input.size(), pos + 17);
        while (pos < fast_limit) {
            const unsigned char d = static_cast<unsigned char>(input[pos]);
            if (d < '0' || d > '9') {
                break;
            }
            acc = acc * 10U + static_cast<std::uint64_t>(d - '0');
            ++pos;
        }
        const bool more_digits_or_float = pos < input.size() && ((static_cast<unsigned char>(input[pos]) >= '0' && static_cast<unsigned char>(input[pos]) <= '9') || input[pos] == '.' || input[pos] == 'e' || input[pos] == 'E');
        if (!more_digits_or_float) {
            if constexpr (std::is_signed_v<number_t_type>) {
                constexpr auto max_mag = static_cast<std::uint64_t>((std::numeric_limits<number_t_type>::max)());
                if (negative) {
                    if (acc > max_mag + 1U) {
                        return false;
                    }
                    value = acc == max_mag + 1U ? (std::numeric_limits<number_t_type>::min)() : static_cast<number_t_type>(-static_cast<std::int64_t>(acc));
                } else {
                    if (acc > max_mag) {
                        return false;
                    }
                    value = static_cast<number_t_type>(acc);
                }
            } else {
                if (acc > static_cast<std::uint64_t>((std::numeric_limits<number_t_type>::max)())) {
                    return false;
                }
                value = static_cast<number_t_type>(acc);
            }
            input.remove_prefix(pos);
            return true;
        }
    }

    const auto token = scan_json_number_token(input);
    if (token.length_ == 0) {
        return false;
    }

    const auto number = input.substr(0, token.length_);
    if constexpr (std::is_floating_point_v<number_t_type>) {
        const auto parsed_value = detail::convert_decimal_number<number_t_type>(number, token.nonzero_significand_);
        if (!parsed_value || !std::isfinite(*parsed_value)) {
            return false;
        }
        value = *parsed_value;
    } else {
        number_t_type parsed{};
        const auto [ptr, ec] = std::from_chars(number.data(), number.data() + number.size(), parsed);
        if (ec != std::errc{} || ptr != number.data() + number.size()) {
            return false;
        }
        value = parsed;
    }
    input.remove_prefix(token.length_);
    return true;
}

template <typename visitor_type>
[[nodiscard]] bool consume_json_array_elements(std::string_view& input, std::size_t depth, visitor_type&& visitor) {
    if (depth > max_json_depth) {
        return false;
    }

    auto remaining = input;
    if (!consume_json_char(remaining, '[')) {
        return false;
    }
    skip_json_whitespace(remaining);
    if (!remaining.empty() && remaining.front() == ']') {
        remaining.remove_prefix(1);
        input = remaining;
        return true;
    }

    auto& visitor_ref = visitor;
    while (true) {
        skip_json_whitespace(remaining);
        if (!static_cast<bool>(visitor_ref(remaining))) {
            return false;
        }

        skip_json_whitespace(remaining);
        if (remaining.empty()) {
            return false;
        }
        if (remaining.front() == ']') {
            remaining.remove_prefix(1);
            input = remaining;
            return true;
        }
        if (remaining.front() != ',') {
            return false;
        }
        remaining.remove_prefix(1);
    }
}

template <typename visitor_type, typename key_budget_type>
[[nodiscard]] bool consume_json_object_members(std::string_view& input, std::size_t depth, std::string* decoded_key, visitor_type&& visitor, key_budget_type&& consume_key_bytes) {
    if (depth > max_json_depth) {
        return false;
    }

    auto remaining = input;
    if (!consume_json_char(remaining, '{')) {
        return false;
    }
    skip_json_whitespace(remaining);
    if (!remaining.empty() && remaining.front() == '}') {
        remaining.remove_prefix(1);
        input = remaining;
        return true;
    }

    auto& visitor_ref = visitor;
    while (true) {
        const auto key = parse_json_string(remaining, decoded_key, consume_key_bytes);
        if (!key.has_value() || !consume_json_char(remaining, ':')) {
            return false;
        }
        if (!static_cast<bool>(visitor_ref(*key, remaining))) {
            return false;
        }

        skip_json_whitespace(remaining);
        if (remaining.empty()) {
            return false;
        }
        if (remaining.front() == '}') {
            remaining.remove_prefix(1);
            input = remaining;
            return true;
        }
        if (remaining.front() != ',') {
            return false;
        }
        remaining.remove_prefix(1);
    }
}

template <typename visitor_type>
[[nodiscard]] bool consume_json_object_members(std::string_view& input, std::size_t depth, std::string* decoded_key, visitor_type&& visitor) {
    return consume_json_object_members(input, depth, decoded_key, std::forward<visitor_type>(visitor), [](std::size_t) noexcept {
        return true;
    });
}

[[nodiscard]] bool skip_json_value(std::string_view& input, std::size_t depth) noexcept;

template <typename element_budget_type>
    requires std::is_nothrow_invocable_r_v<bool, element_budget_type&>
[[nodiscard]] bool skip_json_array(std::string_view& input, std::size_t depth, element_budget_type& consume_element) noexcept {
    return detail::skip_json_array_impl(input, depth, [](void* context) noexcept -> bool {
        return static_cast<bool>((*static_cast<element_budget_type*>(context))());
    }, const_cast<void*>(static_cast<const void*>(std::addressof(consume_element))));
}

template <typename element_budget_type>
    requires std::is_nothrow_invocable_r_v<bool, element_budget_type&>
[[nodiscard]] bool skip_json_object(std::string_view& input, std::size_t depth, element_budget_type& consume_element) noexcept {
    return detail::skip_json_object_impl(input, depth, [](void* context) noexcept -> bool {
        return static_cast<bool>((*static_cast<element_budget_type*>(context))());
    }, const_cast<void*>(static_cast<const void*>(std::addressof(consume_element))));
}

template <typename element_budget_type>
    requires std::is_nothrow_invocable_r_v<bool, element_budget_type&>
[[nodiscard]] bool skip_json_value(std::string_view& input, std::size_t depth, element_budget_type& consume_element) noexcept {
    return detail::skip_json_value_impl(input, depth, [](void* context) noexcept -> bool {
        return static_cast<bool>((*static_cast<element_budget_type*>(context))());
    }, const_cast<void*>(static_cast<const void*>(std::addressof(consume_element))));
}

enum class json_object_visit_result : unsigned char {
    complete,
    stopped,
    invalid,
};

template <typename visitor_type, typename key_allocation_type>
[[nodiscard]] bool consume_json_object_fields(std::string_view& input, std::size_t depth, visitor_type&& visitor, key_allocation_type&& consume_key_allocation) {
    auto& visitor_ref = visitor;
    std::string decoded_key;
    bool key_started = false;
    return consume_json_object_members(input, depth, &decoded_key, [&](const json_string_token& key, std::string_view& value_input) {
        key_started = false;
        if (key.encoding() == json_string_encoding::escaped) {
            return static_cast<bool>(visitor_ref(std::string_view(decoded_key), value_input));
        }
        return static_cast<bool>(visitor_ref(key.raw(), value_input));
    }, [&](std::size_t bytes_value) {
        const bool first = !std::exchange(key_started, true);
        return consume_key_allocation(bytes_value, first);
    });
}

template <typename visitor_type>
[[nodiscard]] bool consume_json_object_fields(std::string_view& input, std::size_t depth, visitor_type&& visitor) {
    return consume_json_object_fields(input, depth, std::forward<visitor_type>(visitor), [](std::size_t, bool) noexcept {
        return true;
    });
}

template <typename visitor_type>
    requires std::predicate<visitor_type&, std::string_view, std::string_view>
[[nodiscard]] json_object_visit_result visit_json_object_fields(std::string_view body, visitor_type&& visitor) {
    auto input = body;
    auto& visitor_ref = visitor;
    bool stopped = false;
    const bool consumed = consume_json_object_fields(input, 0, [&visitor_ref, &stopped](std::string_view key, std::string_view& value_input) {
        const auto value_start = value_input;
        if (!skip_json_value(value_input, 1)) {
            return false;
        }
        const auto value = value_start.substr(0, value_start.size() - value_input.size());
        stopped = !visitor_ref(key, value);
        return !stopped;
    });
    if (stopped) {
        return json_object_visit_result::stopped;
    }
    if (!consumed) {
        return json_object_visit_result::invalid;
    }
    skip_json_whitespace(input);
    return input.empty() ? json_object_visit_result::complete : json_object_visit_result::invalid;
}

}  // namespace ruvia
