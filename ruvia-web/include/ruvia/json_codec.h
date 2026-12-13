#pragma once

#include <algorithm>
#include <charconv>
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
#include "ruvia/byte_view.h"
#include "ruvia/decimal_text.h"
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
    return parse_finite_float<t_type>(validated);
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

[[nodiscard]] std::optional<json_string_token> parse_json_string_impl(std::string_view& input, std::string* decoded, bool (*consume_escaped_bytes)(void*, std::size_t), void* context, std::optional<std::string>* deferred = nullptr);
[[nodiscard]] bool skip_json_array_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, bool (*consume_token)(void*) noexcept, void* context) noexcept;
[[nodiscard]] bool skip_json_object_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, bool (*consume_token)(void*) noexcept, void* context) noexcept;
[[nodiscard]] bool skip_json_value_impl(std::string_view& input, std::size_t depth, bool (*consume_element)(void*) noexcept, bool (*consume_token)(void*) noexcept, void* context) noexcept;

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

namespace detail {

template <typename escape_type, typename malformed_type>
constexpr bool visit_json_string_escapes(std::string_view value, const escape_type& escape, const malformed_type& on_malformed) {
    std::size_t i = 0;
    while (i < value.size()) {
        if (!std::is_constant_evaluated()) {
            i = find_json_string_token_byte(value, i);
            if (i == std::string_view::npos) {
                break;
            }
        }
        const auto byte = static_cast<unsigned char>(value[i]);
        if (byte >= 0x80) {
            const auto sequence = ::ruvia::scan_utf8_sequence(value, i);
            if (!sequence.well_formed_ && !on_malformed(i, sequence.length_)) {
                return false;
            }
            i += sequence.length_;
            continue;
        }
        if (!std::is_constant_evaluated() || json_byte_needs_escape(byte)) {
            escape(i, byte);
        }
        ++i;
    }
    return true;
}

}  // namespace detail

// Exact encoded byte size of append_json_string(output, value), including
// surrounding quotes, RFC 8259 escapes, and U+FFFD replacement bytes for each
// maximal ill-formed UTF-8 subpart (Unicode 3.9 D93b).
[[nodiscard]] constexpr std::size_t json_encoded_string_size(std::string_view value) noexcept {
    std::size_t size = value.size() + 2;
    (void)detail::visit_json_string_escapes(value, [&size](std::size_t, unsigned char byte) noexcept {
        size += json_escaped_byte_size(byte) - 1;
    }, [&size](std::size_t, std::size_t width) noexcept {
        size = size - width + 3;
        return true;
    });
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

namespace detail {

enum class json_string_role : bool {
    value,
    member_key,
};

// Caller provides independent input and can discard partial output on failure.
template <json_string_role role, typename output_type>
constexpr bool append_quoted_json_string(output_type& output, std::string_view value) {
    if constexpr (role == json_string_role::member_key) {
        output.push_back(',');
    }
    output.push_back('"');
    std::size_t chunk_begin = 0;
    const auto append_unchanged = [&output, value, &chunk_begin](std::size_t i) {
        if (i > chunk_begin) {
            output.append(value.substr(chunk_begin, i - chunk_begin));
        }
    };
    const auto on_invalid_utf8 = [&] {
        if constexpr (role == json_string_role::member_key) {
            return [](std::size_t, std::size_t) noexcept {
                return false;
            };
        } else {
            return [&output, &append_unchanged, &chunk_begin](std::size_t i, std::size_t width) {
                append_unchanged(i);
                output.append(std::string_view("\xEF\xBF\xBD"));
                chunk_begin = i + width;
                return true;
            };
        }
    }();
    const bool complete = visit_json_string_escapes(value, [&](std::size_t i, unsigned char byte) {
        append_unchanged(i);
        append_json_escape(output, byte);
        chunk_begin = i + 1;
    }, on_invalid_utf8);
    if (!complete) {
        return false;
    }
    append_unchanged(value.size());
    output.push_back('"');
    if constexpr (role == json_string_role::member_key) {
        output.push_back(':');
    }
    return true;
}

template <json_string_role role, typename output_type>
constexpr bool append_json_text(output_type& output, std::string_view value) {
    if constexpr (std::same_as<output_type, std::string>) {
        if (value.empty() || (!std::is_constant_evaluated() && !address_within_closed_range(value.data(), output.data(), output.size()))) {
            const auto initial_size = output.size();
            try {
                if (append_quoted_json_string<role>(output, value)) {
                    return true;
                }
            } catch (...) {
                output.resize(initial_size);
                throw;
            }
            output.resize(initial_size);
            return false;
        }
    } else if constexpr (role == json_string_role::value) {
        return append_quoted_json_string<role>(output, value);
    }

    // Stage aliased input and keys for sinks that cannot retract a rejected prefix.
    std::string staged;
    constexpr std::size_t punctuation = role == json_string_role::member_key ? 2 : 0;
    staged.reserve(json_string_size_hint(value) + punctuation);
    if (!append_quoted_json_string<role>(staged, value)) {
        return false;
    }
    output.append(std::string_view(staged));
    return true;
}

}  // namespace detail

// Escapes and appends a JSON string (RFC 8259 §7-8), substituting U+FFFD for
// each maximal ill-formed UTF-8 subpart (Unicode 3.9 D93b).
template <typename output_type>
inline void append_json_string(output_type& output, std::string_view value) {
    (void)detail::append_json_text<detail::json_string_role::value>(output, value);
}

template <typename output_type>
[[nodiscard]] constexpr bool append_json_member_key(output_type& output, std::string_view name) {
    return detail::append_json_text<detail::json_string_role::member_key>(output, name);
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
    friend std::optional<json_string_token> detail::parse_json_string_impl(std::string_view& input, std::string* decoded, bool (*consume_escaped_bytes)(void*, std::size_t), void* context, std::optional<std::string>* deferred);
    json_string_token(std::string_view raw, json_string_encoding encoding) noexcept :
        raw_(raw),
        encoding_(encoding) {}

    std::string_view raw_;
    json_string_encoding encoding_;
};

namespace detail {

template <typename escaped_budget_type>
[[nodiscard]] std::optional<json_string_token> parse_json_string_with_budget(std::string_view& input, std::string* decoded, escaped_budget_type&& consume_escaped_bytes, std::optional<std::string>* deferred = nullptr) {
    auto budget = std::ref(consume_escaped_bytes);
    return parse_json_string_impl(input, decoded, [](void* context, std::size_t bytes_value) -> bool {
        return static_cast<bool>((*static_cast<decltype(budget)*>(context))(bytes_value));
    }, &budget, deferred);
}

}  // namespace detail

template <typename escaped_budget_type>
[[nodiscard]] inline std::optional<json_string_token> parse_json_string(std::string_view& input, std::string* decoded, escaped_budget_type&& consume_escaped_bytes) {
    return detail::parse_json_string_with_budget(input, decoded, std::forward<escaped_budget_type>(consume_escaped_bytes));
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
            } else {
                negative = true;
                pos = 1;
                if (pos >= input.size()) {
                    return false;
                }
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
        if (!parsed_value) {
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

namespace detail {

template <typename visitor_type, typename parse_key_type>
[[nodiscard]] bool consume_json_members(std::string_view& input, std::size_t depth, visitor_type&& visitor, const parse_key_type& parse_key) {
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
        const auto key = parse_key(remaining);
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

}  // namespace detail

template <typename visitor_type, typename key_budget_type>
[[nodiscard]] bool consume_json_object_members(std::string_view& input, std::size_t depth, std::string* decoded_key, visitor_type&& visitor, key_budget_type&& consume_key_bytes) {
    return detail::consume_json_members(input, depth, std::forward<visitor_type>(visitor), [decoded_key, &consume_key_bytes](std::string_view& key_input) {
        return parse_json_string(key_input, decoded_key, consume_key_bytes);
    });
}

template <typename visitor_type>
[[nodiscard]] bool consume_json_object_members(std::string_view& input, std::size_t depth, std::string* decoded_key, visitor_type&& visitor) {
    return consume_json_object_members(input, depth, decoded_key, std::forward<visitor_type>(visitor), [](std::size_t) noexcept {
        return true;
    });
}

[[nodiscard]] bool skip_json_value(std::string_view& input, std::size_t depth) noexcept;

namespace detail {

// Only the synchronous borrow crosses void*: the target may be a function.
// The implicit return conversion is the one checked by is_nothrow_invocable_r.
template <typename element_budget_type>
[[nodiscard]] bool consume_json_element(void* context) noexcept {
    return (*static_cast<std::reference_wrapper<element_budget_type>*>(context))();
}

}  // namespace detail

template <typename element_budget_type>
    requires std::is_nothrow_invocable_r_v<bool, element_budget_type&>
[[nodiscard]] bool skip_json_array(std::string_view& input, std::size_t depth, element_budget_type& consume_element) noexcept {
    std::reference_wrapper<element_budget_type> budget(consume_element);
    return detail::skip_json_array_impl(input, depth, detail::consume_json_element<element_budget_type>, nullptr, &budget);
}

template <typename element_budget_type>
    requires std::is_nothrow_invocable_r_v<bool, element_budget_type&>
[[nodiscard]] bool skip_json_object(std::string_view& input, std::size_t depth, element_budget_type& consume_element) noexcept {
    std::reference_wrapper<element_budget_type> budget(consume_element);
    return detail::skip_json_object_impl(input, depth, detail::consume_json_element<element_budget_type>, nullptr, &budget);
}

template <typename element_budget_type>
    requires std::is_nothrow_invocable_r_v<bool, element_budget_type&>
[[nodiscard]] bool skip_json_value(std::string_view& input, std::size_t depth, element_budget_type& consume_element) noexcept {
    std::reference_wrapper<element_budget_type> budget(consume_element);
    return detail::skip_json_value_impl(input, depth, detail::consume_json_element<element_budget_type>, nullptr, &budget);
}

namespace detail {

template <typename budget_type>
concept json_skip_budget = requires(budget_type& budget) {
    { budget.consume_element() } noexcept -> std::same_as<bool>;
    { budget.consume_scanned_token() } noexcept -> std::same_as<bool>;
};

template <json_skip_budget budget_type>
[[nodiscard]] bool skip_json_value_with_budget(std::string_view& input, std::size_t depth, budget_type& budget) noexcept {
    return skip_json_value_impl(input, depth, [](void* context) noexcept -> bool {
        return static_cast<budget_type*>(context)->consume_element();
    }, [](void* context) noexcept -> bool {
        return static_cast<budget_type*>(context)->consume_scanned_token();
    }, std::addressof(budget));
}

}  // namespace detail

enum class json_object_visit_result : unsigned char {
    complete,
    stopped,
    invalid,
};

template <typename visitor_type, typename key_allocation_type>
[[nodiscard]] bool consume_json_object_fields(std::string_view& input, std::size_t depth, visitor_type&& visitor, key_allocation_type&& consume_key_allocation) {
    auto& visitor_ref = visitor;
    std::optional<std::string> decoded_key;
    bool key_started = false;
    return detail::consume_json_members(input, depth, [&](const json_string_token& key, std::string_view& value_input) {
        key_started = false;
        if (key.encoding() == json_string_encoding::escaped) {
            return static_cast<bool>(visitor_ref(std::string_view(*decoded_key), value_input));
        }
        return static_cast<bool>(visitor_ref(key.raw(), value_input));
    }, [&](std::string_view& key_input) {
        return detail::parse_json_string_with_budget(key_input, nullptr, [&](std::size_t bytes_value) {
            const bool first = !std::exchange(key_started, true);
            return consume_key_allocation(bytes_value, first);
        }, &decoded_key);
    });
}

template <typename visitor_type>
[[nodiscard]] bool consume_json_object_fields(std::string_view& input, std::size_t depth, visitor_type&& visitor) {
    return consume_json_object_fields(input, depth, std::forward<visitor_type>(visitor), [](std::size_t, bool) noexcept {
        return true;
    });
}

// Borrow the visitor synchronously, once per field until it returns false.
// Escaped keys borrow scratch only during the call; raw values borrow body.
template <typename visitor_type>
    requires std::predicate<visitor_type&, std::string_view, std::string_view>
[[nodiscard]] json_object_visit_result visit_json_object_fields(std::string_view body, visitor_type&& visitor) {
    bool stopped = false;
    const bool consumed = consume_json_object_fields(body, 0, [&visitor, &stopped](std::string_view key, std::string_view& value_input) {
        const auto value_start = value_input;
        if (!skip_json_value(value_input, 1)) {
            return false;
        }
        stopped = !std::invoke(visitor, std::move(key), value_start.substr(0, value_start.size() - value_input.size()));
        return !stopped;
    });
    if (!consumed) {
        return stopped ? json_object_visit_result::stopped : json_object_visit_result::invalid;
    }
    skip_json_whitespace(body);
    return body.empty() ? json_object_visit_result::complete : json_object_visit_result::invalid;
}

}  // namespace ruvia
