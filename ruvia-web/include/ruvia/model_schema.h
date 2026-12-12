#pragma once

#include <array>
#include <bit>
#include <bitset>
#include <cmath>
#include <compare>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <tl/expected.hpp>

#include "ruvia/fixed_string.h"
#include "ruvia/json_codec.h"
#include "ruvia/json_value.h"
#include "ruvia/model_value.h"
#include "ruvia/utf8.h"
#include "ruvia/validation_issue.h"

namespace ruvia::detail {

template <typename t_type>
inline constexpr bool is_form_scalar_or_text = is_ruvia_string<t_type> || is_model_scalar<t_type> || is_ruvia_enum<t_type> || is_ruvia_uuid<t_type> || is_ruvia_decimal<t_type> || is_chrono_timestamp<t_type> || is_civil_date<t_type>;

template <typename t_type>
inline constexpr bool is_form_field = is_form_scalar_or_text<t_type> || (is_ruvia_array<t_type> && [] {
    if constexpr (is_ruvia_array<t_type>) {
        return is_form_scalar_or_text<typename std::remove_cvref_t<t_type>::value_type>;
    }
    return false;
}());

template <typename t_type>
inline constexpr bool is_validation_number = (std::is_arithmetic_v<std::remove_cvref_t<t_type>> && !std::is_same_v<std::remove_cvref_t<t_type>, bool>) || is_ruvia_decimal<t_type>;

template <typename integer_type, typename floating_type>
[[nodiscard]] std::partial_ordering compare_validation_integer_floating(integer_type integer, floating_type floating) noexcept {
    if (std::isnan(floating)) {
        return std::partial_ordering::unordered;
    }
    const auto upper = std::ldexp(floating_type{1}, std::numeric_limits<integer_type>::digits);
    if (floating >= upper) {
        return std::partial_ordering::less;
    }
    const auto lower = std::is_signed_v<integer_type> ? -upper : floating_type{0};
    if (floating < lower) {
        return std::partial_ordering::greater;
    }
    const auto truncated = static_cast<integer_type>(floating);
    if (std::cmp_less(integer, truncated)) {
        return std::partial_ordering::less;
    }
    if (std::cmp_greater(integer, truncated)) {
        return std::partial_ordering::greater;
    }
    const auto whole = std::trunc(floating);
    if (whole < floating) {
        return std::partial_ordering::less;
    }
    if (whole > floating) {
        return std::partial_ordering::greater;
    }
    return std::partial_ordering::equivalent;
}

template <typename left_type, typename right_type>
[[nodiscard]] bool validation_less(const left_type& left, const right_type& right) {
    using l_t = std::remove_cvref_t<left_type>;
    using r_t = std::remove_cvref_t<right_type>;
    if constexpr (is_ruvia_decimal<l_t> && is_ruvia_decimal<r_t>) {
        return left < right;
    } else if constexpr (is_ruvia_decimal<l_t> && detail::is_model_integer<r_t>) {
        return left < decimal(right);
    } else if constexpr (detail::is_model_integer<l_t> && is_ruvia_decimal<r_t>) {
        return decimal(left) < right;
    } else if constexpr (is_ruvia_decimal<l_t> && (std::same_as<r_t, std::string_view> || std::convertible_to<const r_t&, std::string_view>)) {
        return left < decimal(std::string_view(right));
    } else if constexpr (!is_validation_number<l_t> || !is_validation_number<r_t>) {
        return left < right;
    } else if constexpr (std::is_integral_v<l_t> && std::is_integral_v<r_t>) {
        return std::cmp_less(+left, +right);
    } else if constexpr (std::is_integral_v<l_t> && std::is_floating_point_v<r_t>) {
        return compare_validation_integer_floating(+left, right) == std::partial_ordering::less;
    } else if constexpr (std::is_floating_point_v<l_t> && std::is_integral_v<r_t>) {
        return compare_validation_integer_floating(+right, left) == std::partial_ordering::greater;
    } else {
        return left < right;
    }
}

template <typename left_type, typename right_type>
[[nodiscard]] bool validation_greater(const left_type& left, const right_type& right) {
    using l_t = std::remove_cvref_t<left_type>;
    using r_t = std::remove_cvref_t<right_type>;
    if constexpr (!is_ruvia_decimal<l_t> && !is_ruvia_decimal<r_t> && (!is_validation_number<l_t> || !is_validation_number<r_t>)) {
        if constexpr (requires { left > right; }) {
            return left > right;
        } else {
            return right < left;
        }
    } else {
        return validation_less(right, left);
    }
}

template <typename left_type, typename right_type>
[[nodiscard]] bool validation_less_equal(const left_type& left, const right_type& right) {
    return !validation_greater(left, right);
}

template <typename left_type, typename right_type>
[[nodiscard]] bool validation_greater_equal(const left_type& left, const right_type& right) {
    return !validation_less(left, right);
}

}  // namespace ruvia::detail

namespace ruvia::detail::model {

enum class pattern_atom_kind : unsigned char {
    literal,
    digit,
    word,
    space,
};

enum class pattern_quantifier : unsigned char {
    one,
    zero_or_one,
    zero_or_more,
    one_or_more,
};

class pattern_byte_set final {
public:
    constexpr void insert(unsigned char byte) noexcept {
        words_[byte >> 6] |= std::uint64_t{1} << (byte & 63U);
    }

    constexpr void invert() noexcept {
        for (auto& word : words_) {
            word = ~word;
        }
    }

    [[nodiscard]] constexpr bool contains(char value) const noexcept {
        const auto byte = static_cast<unsigned char>(value);
        return ((words_[byte >> 6] >> (byte & 63U)) & 1U) != 0;
    }

private:
    std::array<std::uint64_t, 4> words_{};
};

struct pattern_atom final {
    pattern_byte_set bytes_{};
    pattern_quantifier quantifier_{pattern_quantifier::one};
};

template <std::size_t capacity>
struct pattern_plan final {
    bool valid_{false};
    std::size_t count_{0};
    std::array<pattern_atom, capacity> atoms_{};
};

[[nodiscard]] constexpr bool is_pattern_meta(char c) noexcept {
    switch (c) {
        case '^':
        case '$':
        case '[':
        case ']':
        case '(':
        case ')':
        case '{':
        case '}':
        case '|':
        case '+':
        case '*':
        case '?':
        case '.':
        case '\\':
            return true;
        default:
            return false;
    }
}

[[nodiscard]] constexpr bool is_pattern_digit(char c) noexcept {
    return c >= '0' && c <= '9';
}

[[nodiscard]] constexpr bool is_pattern_word(char c) noexcept {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
}

[[nodiscard]] constexpr bool is_pattern_space(char c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
}

struct pattern_class_member final {
    pattern_atom_kind kind_{pattern_atom_kind::literal};
    unsigned char first_{0};
    unsigned char last_{0};
};

[[nodiscard]] constexpr bool decode_pattern_escape(char escape, pattern_atom_kind& kind) noexcept {
    switch (escape) {
        case 'd':
            kind = pattern_atom_kind::digit;
            return true;
        case 'w':
            kind = pattern_atom_kind::word;
            return true;
        case 's':
            kind = pattern_atom_kind::space;
            return true;
        default:
            kind = pattern_atom_kind::literal;
            return escape == '_' || !is_pattern_word(escape);
    }
}

[[nodiscard]] constexpr bool consume_pattern_class_atom(std::string_view pattern, std::size_t end, std::size_t& cursor, pattern_class_member& member) noexcept {
    if (cursor >= end) {
        return false;
    }
    char value = pattern[cursor++];
    member.kind_ = pattern_atom_kind::literal;
    if (value == '\\') {
        if (cursor >= end) {
            return false;
        }
        value = pattern[cursor++];
        if (!decode_pattern_escape(value, member.kind_)) {
            return false;
        }
    }
    member.first_ = static_cast<unsigned char>(value);
    member.last_ = member.first_;
    return true;
}

[[nodiscard]] constexpr bool consume_pattern_class_member(std::string_view pattern, std::size_t end, std::size_t& cursor, pattern_class_member& member) noexcept {
    if (!consume_pattern_class_atom(pattern, end, cursor, member)) {
        return false;
    }
    if (cursor + 1 < end && pattern[cursor] == '-') {
        ++cursor;
        pattern_class_member last;
        if (!consume_pattern_class_atom(pattern, end, cursor, last) || member.kind_ != pattern_atom_kind::literal || last.kind_ != pattern_atom_kind::literal || member.first_ > last.first_) {
            return false;
        }
        member.last_ = last.first_;
    }
    return true;
}

constexpr void insert_pattern_member(pattern_byte_set& bytes_set, const pattern_class_member& member) noexcept {
    for (unsigned byte = 0; byte < 256; ++byte) {
        const auto value = static_cast<char>(byte);
        bool matches = false;
        switch (member.kind_) {
            case pattern_atom_kind::literal:
                matches = byte >= member.first_ && byte <= member.last_;
                break;
            case pattern_atom_kind::digit:
                matches = is_pattern_digit(value);
                break;
            case pattern_atom_kind::word:
                matches = is_pattern_word(value);
                break;
            case pattern_atom_kind::space:
                matches = is_pattern_space(value);
                break;
        }
        if (matches) {
            bytes_set.insert(static_cast<unsigned char>(byte));
        }
    }
}

[[nodiscard]] constexpr bool compile_pattern_class(std::string_view pattern, std::size_t begin, std::size_t end, pattern_byte_set& bytes_set) noexcept {
    if (begin >= end) {
        return false;
    }
    for (std::size_t cursor = begin; cursor < end;) {
        pattern_class_member member;
        if (!consume_pattern_class_member(pattern, end, cursor, member)) {
            return false;
        }
        insert_pattern_member(bytes_set, member);
    }
    return true;
}

inline constexpr std::size_t max_pattern_bytes = 256;

template <std::size_t capacity>
[[nodiscard]] constexpr bool append_pattern_atom(std::string_view pattern, std::size_t end, std::size_t& cursor_value, pattern_plan<capacity>& plan) noexcept {
    if (cursor_value >= end || plan.count_ >= capacity) {
        return false;
    }

    pattern_atom atom{};
    const char c = pattern[cursor_value];
    if (c == '[') {
        ++cursor_value;
        bool negate = false;
        if (cursor_value < end && pattern[cursor_value] == '^') {
            negate = true;
            ++cursor_value;
        }
        const auto class_begin = cursor_value;
        for (; cursor_value < end; ++cursor_value) {
            if (pattern[cursor_value] == '\\') {
                ++cursor_value;
                continue;
            }
            if (pattern[cursor_value] == ']') {
                const auto class_end = cursor_value++;
                if (!compile_pattern_class(pattern, class_begin, class_end, atom.bytes_)) {
                    return false;
                }
                if (negate) {
                    atom.bytes_.invert();
                }
                plan.atoms_[plan.count_++] = atom;
                return true;
            }
        }
        return false;
    }

    pattern_class_member member;
    if (c == '\\') {
        if (cursor_value + 1 >= end) {
            return false;
        }
        const char escaped = pattern[++cursor_value];
        if (!decode_pattern_escape(escaped, member.kind_)) {
            return false;
        }
        member.first_ = static_cast<unsigned char>(escaped);
        member.last_ = member.first_;
        insert_pattern_member(atom.bytes_, member);
    } else if (c == '.') {
        atom.bytes_.insert(static_cast<unsigned char>('\n'));
        atom.bytes_.invert();
    } else if (is_pattern_meta(c)) {
        return false;
    } else {
        atom.bytes_.insert(static_cast<unsigned char>(c));
    }
    ++cursor_value;
    plan.atoms_[plan.count_++] = atom;
    return true;
}

template <std::size_t capacity>
[[nodiscard]] constexpr pattern_plan<capacity> compile_pattern_plan(std::string_view pattern) noexcept {
    pattern_plan<capacity> plan{};
    if (pattern.size() > max_pattern_bytes || pattern.size() < 2 || pattern.front() != '^' || pattern.back() != '$') {
        return plan;
    }

    const std::size_t pattern_end = pattern.size() - 1;
    std::size_t cursor_value = 1;
    while (cursor_value < pattern_end) {
        const std::size_t index = plan.count_;
        if (!append_pattern_atom(pattern, pattern_end, cursor_value, plan)) {
            return {};
        }

        if (cursor_value < pattern_end && (pattern[cursor_value] == '*' || pattern[cursor_value] == '+' || pattern[cursor_value] == '?')) {
            switch (pattern[cursor_value++]) {
                case '*':
                    plan.atoms_[index].quantifier_ = pattern_quantifier::zero_or_more;
                    break;
                case '+':
                    plan.atoms_[index].quantifier_ = pattern_quantifier::one_or_more;
                    break;
                case '?':
                    plan.atoms_[index].quantifier_ = pattern_quantifier::zero_or_one;
                    break;
                default:
                    return {};
            }
        }
    }

    plan.valid_ = true;
    return plan;
}

template <fixed_string pattern>
struct compiled_pattern_plan final {
    static constexpr std::size_t capacity = pattern.view().size() < max_pattern_bytes ? pattern.view().size() : max_pattern_bytes;
    static constexpr auto value = compile_pattern_plan<capacity>(pattern.view());
    static_assert(value.valid_,
        "matches_pattern / pattern_rule (RUVIA_PATTERN) support only anchored patterns using literals, '.', character classes, \\d, \\w, \\s, and '*', '+', '?'. "
        "Escaped letters and digits other than \\d, \\w, \\s (such as \\n or \\D) are unsupported. "
        "Ranges require ordered single-character endpoints. Use custom_rule (RUVIA_CUSTOM) for other matching logic.");
};

inline constexpr std::size_t max_pattern_match_steps = 1'000'000;

[[nodiscard]] bool match_pattern_atoms(std::span<const pattern_atom> atoms, std::string_view value) noexcept;

template <typename t_type>
[[nodiscard]] std::size_t model_size(const t_type& value) noexcept {
    if constexpr (requires { value.view(); }) {
        return value.view().size();
    } else {
        return value.size();
    }
}

template <typename t_type>
[[nodiscard]] std::string_view model_string(const t_type& value) noexcept {
    if constexpr (requires { value.view(); }) {
        return value.view();
    } else {
        return std::string_view(value);
    }
}

// Text accepted by the standalone text rules: ruvia::string fields or any value viewable as std::string_view.
template <typename t_type>
inline constexpr bool is_rule_text = detail::is_ruvia_string<t_type> || std::is_convertible_v<const std::remove_cvref_t<t_type>&, std::string_view>;

// D4: min_rule / max_rule apply to numbers, bytes, arrays, and maps.
// Strings use explicit min_bytes_rule / max_bytes_rule or min_chars_rule / max_chars_rule.
template <typename t_type>
[[nodiscard]] constexpr bool model_has_container_size_rule() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    return detail::is_ruvia_bytes<value_type> || detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type> || detail::is_ruvia_map<value_type>;
}

template <typename t_type>
[[nodiscard]] constexpr bool model_has_number_rule() noexcept {
    using value_type = std::remove_cvref_t<t_type>;
    return (detail::is_model_scalar<value_type> && !std::is_same_v<value_type, bool>) || detail::is_ruvia_decimal<value_type>;
}

template <auto bound_type>
[[nodiscard]] consteval bool valid_model_size_bound() {
    if constexpr (std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>) {
        return std::in_range<std::size_t>(+bound_type);
    } else {
        return false;
    }
}

template <auto bound_type, typename value_type, typename compare_type>
[[nodiscard]] bool beyond_model_bound(const value_type& value, compare_type beyond) {
    static_assert(!detail::is_ruvia_string<value_type>, "min_rule/max_rule (RUVIA_MIN/RUVIA_MAX) do not accept ruvia::string; use min_bytes_rule/max_bytes_rule or min_chars_rule/max_chars_rule");
    if constexpr (model_has_container_size_rule<value_type>()) {
        static_assert(valid_model_size_bound<bound_type>(), "container size rules require a nonnegative integral bound representable as size_t");
        return beyond(model_size(value), bound_type);
    } else if constexpr (model_has_number_rule<value_type>()) {
        if constexpr (std::is_integral_v<std::remove_cvref_t<value_type>>) {
            static_assert(std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>, "integer values require an integral bound");
        }
        if constexpr (detail::is_ruvia_decimal<value_type> && requires { bound_type.view(); }) {
            return beyond(value, decimal(bound_type.view()));
        } else {
            return beyond(value, bound_type);
        }
    } else {
        static_assert(detail::always_false<value_type>, "min_rule/max_rule (RUVIA_MIN/RUVIA_MAX) require a numeric, bytes, array, or map value");
    }
}

template <auto bound_type, typename value_type, typename compare_type>
[[nodiscard]] bool beyond_strict_number_bound(const value_type& value, compare_type beyond) {
    static_assert(model_has_number_rule<value_type>(), "gt_rule/lt_rule (RUVIA_GT/RUVIA_LT) require a numeric value");
    if constexpr (std::is_integral_v<std::remove_cvref_t<value_type>>) {
        static_assert(std::is_integral_v<decltype(bound_type)> && !std::is_same_v<decltype(bound_type), bool>, "integer values require an integral bound");
    }
    if constexpr (detail::is_ruvia_decimal<value_type> && requires { bound_type.view(); }) {
        return beyond(value, decimal(bound_type.view()));
    } else {
        return beyond(value, bound_type);
    }
}

// Calls `visitor(element, segment)` for each array index or map key until it returns false.
template <typename value_type, typename visitor_type>
[[nodiscard]] bool visit_rule_elements(const value_type& value, visitor_type& visitor) {
    if constexpr (detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type>) {
        std::size_t index = 0;
        for (const typename value_type::value_type& element : value) {
            if (!visitor(element, index++)) {
                return false;
            }
        }
        return true;
    } else if constexpr (detail::is_ruvia_map<value_type>) {
        for (const auto& entry : value) {
            if (!visitor(entry.value_, entry.key_.view())) {
                return false;
            }
        }
        return true;
    } else {
        static_assert(detail::always_false<value_type>, "each_rule (RUVIA_EACH) requires an array, boxed_array, or map value");
    }
}

}  // namespace ruvia::detail::model

namespace ruvia {

enum class naming_convention : std::uint8_t {
    identity,
    camel_case,
};

namespace detail {

template <fixed_string input>
[[nodiscard]] consteval std::size_t camel_case_length() noexcept {
    const auto text = input.view();
    std::size_t length = 0;
    bool capitalize_next = false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char ch = text[i];
        if (ch == '_' && length != 0 && i + 1 < text.size() && text[i + 1] != '_') {
            capitalize_next = true;
            continue;
        }
        (void)capitalize_next;
        capitalize_next = false;
        ++length;
    }
    return length;
}

template <fixed_string input, naming_convention convention>
[[nodiscard]] consteval auto apply_naming_convention() noexcept {
    if constexpr (convention == naming_convention::identity) {
        return input;
    } else {
        constexpr std::size_t out_len = camel_case_length<input>();
        fixed_string<out_len + 1> result{};
        const auto text = input.view();
        std::size_t out = 0;
        bool capitalize_next = false;
        for (std::size_t i = 0; i < text.size(); ++i) {
            char ch = text[i];
            if (ch == '_' && out != 0 && i + 1 < text.size() && text[i + 1] != '_') {
                capitalize_next = true;
                continue;
            }
            if (capitalize_next && ch >= 'a' && ch <= 'z') {
                ch = static_cast<char>(ch - 'a' + 'A');
            }
            capitalize_next = false;
            result.value_[out++] = ch;
        }
        result.value_[out] = '\0';
        return result;
    }
}

}  // namespace detail

// Syntactic e-mail shape check: one '@', nonempty local part, dotted domain without empty labels at
// either end or "..", and no ASCII control or space bytes. It is not an RFC 5322 address parser.
[[nodiscard]] bool is_email_like(std::string_view value) noexcept;

// Whole-string match against a pattern compiled and validated at compile time. Backtracking is
// bounded by detail::model::max_pattern_match_steps; exhausting the budget reports no match.
template <fixed_string pattern>
[[nodiscard]] bool matches_pattern(std::string_view value) noexcept {
    constexpr const auto& plan = detail::model::compiled_pattern_plan<pattern>::value;
    return detail::model::match_pattern_atoms(std::span<const detail::model::pattern_atom>(plan.atoms_.data(), plan.count_), value);
}

template <typename... inner_rule_types>
struct each_rule;

namespace detail::model {

template <typename rule_type>
inline constexpr bool is_each_rule = false;

template <typename... inner_rule_types>
inline constexpr bool is_each_rule<each_rule<inner_rule_types...>> = true;

}  // namespace detail::model

// A leaf rule is a stateless type with static `code`, `message`, and `accepts(value)`;
// `each_rule` applies leaf or nested rules to every container element.
template <typename rule_type>
concept validation_rule = std::is_empty_v<rule_type> && (requires { typename rule_type::ruvia_each_rule_marker_type; } || requires {
    { rule_type::code } -> std::convertible_to<std::string_view>;
    { rule_type::message } -> std::convertible_to<std::string_view>;
});

template <auto bound, fixed_string error_message>
struct min_rule final {
    static constexpr std::string_view code = "too_small";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return !detail::model::beyond_model_bound<bound>(value, [](const auto& left, const auto& right) {
            return detail::validation_less(left, right);
        });
    }
};

template <auto bound, fixed_string error_message>
struct max_rule final {
    static constexpr std::string_view code = "too_big";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return !detail::model::beyond_model_bound<bound>(value, [](const auto& left, const auto& right) {
            return detail::validation_greater(left, right);
        });
    }
};

template <auto bound, fixed_string error_message>
struct gt_rule final {
    static constexpr std::string_view code = "too_small";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return !detail::model::beyond_strict_number_bound<bound>(value, [](const auto& left, const auto& right) {
            return detail::validation_less_equal(left, right);
        });
    }
};

template <auto bound, fixed_string error_message>
struct lt_rule final {
    static constexpr std::string_view code = "too_big";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return !detail::model::beyond_strict_number_bound<bound>(value, [](const auto& left, const auto& right) {
            return detail::validation_greater_equal(left, right);
        });
    }
};

template <std::size_t bound, fixed_string error_message>
struct min_bytes_rule final {
    static constexpr std::string_view code = "too_small";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type> || detail::is_ruvia_bytes<value_type>, "min_bytes_rule (RUVIA_MIN_BYTES) requires text or ruvia::bytes");
        if constexpr (detail::is_ruvia_bytes<value_type>) {
            return value.size() >= bound;
        } else {
            return detail::model::model_string(value).size() >= bound;
        }
    }
};

template <std::size_t bound, fixed_string error_message>
struct max_bytes_rule final {
    static constexpr std::string_view code = "too_big";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type> || detail::is_ruvia_bytes<value_type>, "max_bytes_rule (RUVIA_MAX_BYTES) requires text or ruvia::bytes");
        if constexpr (detail::is_ruvia_bytes<value_type>) {
            return value.size() <= bound;
        } else {
            return detail::model::model_string(value).size() <= bound;
        }
    }
};

template <std::size_t bound, fixed_string error_message>
struct min_chars_rule final {
    static constexpr std::string_view code = "too_small";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type>, "min_chars_rule (RUVIA_MIN_CHARS) requires text");
        return utf8_codepoint_count(detail::model::model_string(value)) >= bound;
    }
};

template <std::size_t bound, fixed_string error_message>
struct max_chars_rule final {
    static constexpr std::string_view code = "too_big";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type>, "max_chars_rule (RUVIA_MAX_CHARS) requires text");
        return utf8_codepoint_count(detail::model::model_string(value)) <= bound;
    }
};

template <fixed_string error_message>
struct not_empty_rule final {
    static constexpr std::string_view code = "empty";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        if constexpr (detail::model::is_rule_text<value_type>) {
            return !detail::model::model_string(value).empty();
        } else {
            static_assert(detail::is_ruvia_bytes<value_type> || detail::is_ruvia_array<value_type> || detail::is_ruvia_boxed_array<value_type> || detail::is_ruvia_map<value_type>, "not_empty_rule (RUVIA_NOT_EMPTY) requires text, bytes, array, or map");
            return !value.empty();
        }
    }
};

template <fixed_string error_message>
struct uuid_rule final {
    static constexpr std::string_view code = "uuid";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        static_assert(detail::model::is_rule_text<value_type>, "uuid_rule (RUVIA_UUID) requires text (or use ruvia::uuid as the field type)");
        return uuid::try_parse(detail::model::model_string(value)).has_value();
    }
};

template <fixed_string error_message, fixed_string... values>
struct one_of_rule final {
    static constexpr std::string_view code = "one_of";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        const auto actual = detail::model::model_string(value);
        return ((actual == values.view()) || ...);
    }
};

template <fixed_string error_message>
struct email_rule final {
    static constexpr std::string_view code = "email";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return is_email_like(detail::model::model_string(value));
    }
};

template <fixed_string pattern, fixed_string error_message>
struct pattern_rule final {
private:
    static_assert(detail::model::compiled_pattern_plan<pattern>::value.valid_, "pattern_rule (RUVIA_PATTERN) requires a valid pattern");

public:
    static constexpr std::string_view code = "pattern";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return matches_pattern<pattern>(detail::model::model_string(value));
    }
};

template <auto predicate, fixed_string error_message>
struct custom_rule final {
    static constexpr std::string_view code = "custom";
    static constexpr std::string_view message = error_message.view();

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        return predicate(value);
    }
};

template <typename... inner_rule_types>
struct each_rule final {
    using ruvia_each_rule_marker_type = void;
    static_assert((validation_rule<inner_rule_types> && ... && true), "each_rule (RUVIA_EACH) arguments must be validation rules");

    template <typename value_type>
    [[nodiscard]] static bool accepts(const value_type& value) {
        auto element_accepted = [](const auto& element, const auto&) {
            return (inner_rule_types::accepts(element) && ... && true);
        };
        return detail::model::visit_rule_elements(value, element_accepted);
    }
};

// Field options.
template <auto provider>
struct field_default final {
    using ruvia_default_rule_marker_type = void;
    using ruvia_model_option_marker_type = void;

    [[nodiscard]] static constexpr decltype(auto) value() {
        return provider();
    }
};

template <auto provider>
struct field_initial final {
    using ruvia_initial_rule_marker_type = void;
    using ruvia_model_option_marker_type = void;

    [[nodiscard]] static constexpr decltype(auto) value() {
        return provider();
    }
};

struct field_nullable final {
    using ruvia_model_option_marker_type = void;
};

struct field_omit_empty final {
    using ruvia_model_option_marker_type = void;
};

struct field_emit_null final {
    using ruvia_model_option_marker_type = void;
};

struct field_stringify_int64 final {
    using ruvia_model_option_marker_type = void;
};

struct field_decimal_number final {
    using ruvia_model_option_marker_type = void;
};

template <bytes_encoding encoding_value>
struct field_bytes_encoding final {
    using ruvia_bytes_codec_marker_type = void;
    using ruvia_model_option_marker_type = void;
    static constexpr bytes_encoding encoding = encoding_value;
};

template <fixed_string... alias_names>
struct field_aliases final {
    static_assert(sizeof...(alias_names) > 0, "field_aliases (RUVIA_ALIAS) requires at least one wire alias");
    using ruvia_alias_option_marker_type = void;
    using ruvia_model_option_marker_type = void;
    static constexpr std::array<std::string_view, sizeof...(alias_names)> names{alias_names.view()...};
};

template <fixed_string wire_name_value>
struct field_wire_name final {
    using ruvia_wire_name_option_marker_type = void;
    using ruvia_model_option_marker_type = void;
    static constexpr auto name = wire_name_value;
};

// Model-level options.
template <naming_convention convention_value>
struct model_naming_option final {
    using ruvia_model_level_naming_marker_type = void;
    using ruvia_model_level_option_marker_type = void;
    static constexpr naming_convention convention = convention_value;
};

template <auto check_fn>
struct model_validate_option final {
    using ruvia_model_level_validate_marker_type = void;
    using ruvia_model_level_option_marker_type = void;

    template <typename model_type, typename sink_type>
    static void invoke(const model_type& model_value, sink_type& sink) {
        check_fn(model_value, sink);
    }
};

}  // namespace ruvia

namespace ruvia::detail::model {

template <typename t_type>
[[nodiscard]] bool is_empty_value(const t_type& value) noexcept {
    if constexpr (detail::is_ruvia_string<t_type> || detail::is_ruvia_bytes<t_type> || detail::is_ruvia_array<t_type> || detail::is_ruvia_boxed_array<t_type> || detail::is_ruvia_map<t_type>) {
        return value.empty();
    } else {
        return false;
    }
}

template <typename t_type>
concept optional_like_validation_input = requires(const t_type& value) {
    static_cast<bool>(value);
    *value;
};

template <typename rule_type>
[[nodiscard]] constexpr bool is_default_rule() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_default_rule_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_initial_rule() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_initial_rule_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_bytes_codec_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_bytes_codec_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_alias_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_alias_option_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_wire_name_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_wire_name_option_marker_type; };
}

template <typename rule_type>
[[nodiscard]] constexpr bool is_model_option() noexcept {
    using unwrapped_rule_type = std::remove_cvref_t<rule_type>;
    return requires { typename unwrapped_rule_type::ruvia_model_option_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_option() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_option_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_naming() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_naming_marker_type; };
}

template <typename item_type>
[[nodiscard]] constexpr bool is_model_level_validate() noexcept {
    using unwrapped_type = std::remove_cvref_t<item_type>;
    return requires { typename unwrapped_type::ruvia_model_level_validate_marker_type; };
}

// Single application path shared by field descriptors and validator::check.
#if defined(_MSC_VER)
#pragma warning(push)
// A rule that holds for every value of a field's type leaves the report
// unreachable once inlined; MSVC then warns on otherwise valid models.
#pragma warning(disable : 4702)
#endif
template <typename value_type, typename sink_type, validation_rule rule_type>
    requires(!is_each_rule<rule_type>)
void apply_validation_rule(const value_type& value, const model_path& path, sink_type& sink, rule_type) {
    if (!rule_type::accepts(value)) {
        sink.add_at_path(path, rule_type::code, rule_type::message);
    }
}
#if defined(_MSC_VER)
#pragma warning(pop)
#endif

template <typename value_type, typename sink_type, typename... inner_rule_types>
void apply_validation_rule(const value_type& value, const model_path& path, sink_type& sink, each_rule<inner_rule_types...>) {
    auto apply_to_element = [&path, &sink](const auto& element, const auto& segment) {
        const model_path element_path(path, segment);
        (apply_validation_rule(element, element_path, sink, inner_rule_types{}), ...);
        return true;
    };
    (void)visit_rule_elements(value, apply_to_element);
}

template <typename... rule_types>
class rules final {
public:
    constexpr rules() noexcept {
        static_assert((validation_rule<rule_types> && ... && true), "invalid field validation rule");
    }

    template <typename value_or_view, typename sink_type>
    void validate(bool active, const value_or_view& value, [[maybe_unused]] const model_path& path, [[maybe_unused]] sink_type& sink) const {
        if (!active || !value) {
            return;
        }
        (apply_validation_rule(*value, path, sink, rule_types{}), ...);
    }
};

struct model_issue_sink_access;

}  // namespace ruvia::detail::model

namespace ruvia {

class validator;

namespace detail {
template <typename t_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> finish_model_parse(t_type&& value, std::vector<validation_issue>&& parse_issues = {}, bool force_invalid_format = false);
struct model_validation_access;
}  // namespace detail

class model_issue_sink final {
public:
    explicit model_issue_sink(validator& out RUVIA_LIFETIMEBOUND) noexcept :
        validator_(std::addressof(out)),
        prefix_(root_path_) {}

    model_issue_sink(const model_issue_sink&) = delete;
    model_issue_sink& operator=(const model_issue_sink&) = delete;
    model_issue_sink(model_issue_sink&&) = delete;
    model_issue_sink& operator=(model_issue_sink&&) = delete;
    ~model_issue_sink() = default;

    model_issue_sink& add(std::string_view field, std::string_view code, std::string_view message) & RUVIA_LIFETIMEBOUND {
        const detail::model::model_path target(prefix_, field);
        add_at_path(target, code, message);
        return *this;
    }
    model_issue_sink& add(std::string_view, std::string_view, std::string_view) && = delete;

    template <typename optional_type>
    model_issue_sink& required(const optional_type& value, std::string_view field, std::string_view message = "is required") & RUVIA_LIFETIMEBOUND {
        if (!value) {
            add(field, "required", message);
        }
        return *this;
    }
    template <typename optional_type>
    model_issue_sink& required(const optional_type&, std::string_view, std::string_view = "is required") && = delete;

    template <typename value_or_optional_type, typename min_type, typename max_type>
    model_issue_sink& range(const value_or_optional_type& value, std::string_view field, min_type min_value, max_type max_value, std::string_view message = "is out of range") & RUVIA_LIFETIMEBOUND {
        if constexpr (detail::model::optional_like_validation_input<value_or_optional_type>) {
            if (value) {
                check_range_value(*value, field, min_value, max_value, message);
            }
        } else {
            check_range_value(value, field, min_value, max_value, message);
        }
        return *this;
    }
    template <typename value_or_optional_type, typename min_type, typename max_type>
    model_issue_sink& range(const value_or_optional_type&, std::string_view, min_type, max_type, std::string_view = "is out of range") && = delete;

    template <typename value_or_optional_type>
    model_issue_sink& one_of(const value_or_optional_type& value, std::string_view field, std::initializer_list<std::string_view> allowed, std::string_view message = "is not allowed") & RUVIA_LIFETIMEBOUND {
        if constexpr (detail::model::optional_like_validation_input<value_or_optional_type>) {
            if (value) {
                check_one_of_value(*value, field, allowed, message);
            }
        } else {
            check_one_of_value(value, field, allowed, message);
        }
        return *this;
    }
    template <typename value_or_optional_type>
    model_issue_sink& one_of(const value_or_optional_type&, std::string_view, std::initializer_list<std::string_view>, std::string_view = "is not allowed") && = delete;

    template <typename value_or_optional_type, validation_rule... rule_types>
    model_issue_sink& check(const value_or_optional_type& value, std::string_view field, rule_types...) & RUVIA_LIFETIMEBOUND {
        if constexpr (detail::model::optional_like_validation_input<value_or_optional_type>) {
            if (value) {
                const detail::model::model_path path(prefix_, field);
                (detail::model::apply_validation_rule(*value, path, *this, rule_types{}), ...);
            }
        } else {
            const detail::model::model_path path(prefix_, field);
            (detail::model::apply_validation_rule(value, path, *this, rule_types{}), ...);
        }
        return *this;
    }
    template <typename value_or_optional_type, validation_rule... rule_types>
    model_issue_sink& check(const value_or_optional_type&, std::string_view, rule_types...) && = delete;

private:
    friend class validator;
    friend struct detail::model_validation_access;
    friend struct detail::model::model_issue_sink_access;
    template <typename v_type, typename s_type, validation_rule r_type>
        requires(!detail::model::is_each_rule<r_type>)
    friend void detail::model::apply_validation_rule(const v_type&, const detail::model::model_path&, s_type&, r_type);
    template <typename v_type, typename s_type, typename... inner_types>
    friend void detail::model::apply_validation_rule(const v_type&, const detail::model::model_path&, s_type&, each_rule<inner_types...>);

    static constexpr detail::model::model_path root_path_{};

    model_issue_sink(validator* out, bool* valid_flag, const detail::model::model_path& prefix) noexcept :
        validator_(out),
        valid_flag_(valid_flag),
        prefix_(prefix) {}

    template <typename actual_type, typename min_type, typename max_type>
    void check_range_value(const actual_type& actual, std::string_view field, const min_type& min_value, const max_type& max_value, std::string_view message) {
        if (detail::validation_less(actual, min_value)) {
            add(field, "too_small", message);
        } else if (detail::validation_greater(actual, max_value)) {
            add(field, "too_big", message);
        }
    }

    template <typename actual_type>
    void check_one_of_value(const actual_type& actual_value, std::string_view field, std::initializer_list<std::string_view> allowed, std::string_view message) {
        const auto actual = detail::model::model_string(actual_value);
        for (const auto option : allowed) {
            if (actual == option) {
                return;
            }
        }
        add(field, "one_of", message);
    }

    void add_at_path(const detail::model::model_path& path, std::string_view code, std::string_view message);

    validator* validator_{nullptr};
    bool* valid_flag_{nullptr};
    const detail::model::model_path& prefix_;
    std::optional<std::string> path_{};
};

class validator final {
public:
    using issue_list_type = std::vector<validation_issue>;

    validator() noexcept = default;
    validator(const validator&) = default;
    validator& operator=(const validator& other);
    validator(validator&& other) noexcept;
    validator& operator=(validator&& other) noexcept;
    ~validator() = default;

    validator& add(std::string_view field, std::string_view code, std::string_view message) & RUVIA_LIFETIMEBOUND;
    validator& add(std::string_view, std::string_view, std::string_view) && = delete;

    template <typename optional_type>
    validator& required(const optional_type& value, std::string_view field, std::string_view message = "is required") & RUVIA_LIFETIMEBOUND {
        if (!value) {
            add(field, "required", message);
        }
        return *this;
    }
    template <typename optional_type>
    validator& required(const optional_type&, std::string_view, std::string_view = "is required") && = delete;

    template <typename value_or_optional_type, typename min_type, typename max_type>
    validator& range(const value_or_optional_type& value, std::string_view field, min_type min_value, max_type max_value, std::string_view message = "is out of range") & RUVIA_LIFETIMEBOUND {
        model_issue_sink sink(*this);
        sink.range(value, field, min_value, max_value, message);
        return *this;
    }
    template <typename value_or_optional_type, typename min_type, typename max_type>
    validator& range(const value_or_optional_type&, std::string_view, min_type, max_type, std::string_view = "is out of range") && = delete;

    template <typename value_or_optional_type>
    validator& one_of(const value_or_optional_type& value, std::string_view field, std::initializer_list<std::string_view> allowed, std::string_view message = "is not allowed") & RUVIA_LIFETIMEBOUND {
        model_issue_sink sink(*this);
        sink.one_of(value, field, allowed, message);
        return *this;
    }
    template <typename value_or_optional_type>
    validator& one_of(const value_or_optional_type&, std::string_view, std::initializer_list<std::string_view>, std::string_view = "is not allowed") && = delete;

    // Applies the same rule types as model field descriptors; each_rule issues use `field[i]` / `field.key` paths.
    template <typename value_or_optional_type, validation_rule... rule_types>
    validator& check(const value_or_optional_type& value, std::string_view field, rule_types... rules_value) & RUVIA_LIFETIMEBOUND {
        model_issue_sink sink(*this);
        sink.check(value, field, rules_value...);
        return *this;
    }
    template <typename value_or_optional_type, validation_rule... rule_types>
    validator& check(const value_or_optional_type&, std::string_view, rule_types...) && = delete;

    [[nodiscard]] bool ok() const noexcept {
        return issues_.empty();
    }

    [[nodiscard]] const issue_list_type& issues() const& noexcept RUVIA_LIFETIMEBOUND {
        return issues_;
    }
    [[nodiscard]] const issue_list_type& issues() const&& = delete;

    [[nodiscard]] issue_list_type take_issues() && noexcept;

private:
    template <typename t_type>
    friend tl::expected<t_type, model_parse_error> detail::finish_model_parse(t_type&&, std::vector<validation_issue>&&, bool);

    void prepend_issues(std::vector<validation_issue>&& earlier);

    issue_list_type issues_;
};

inline void model_issue_sink::add_at_path(const detail::model::model_path& path, std::string_view code, std::string_view message) {
    if (valid_flag_ != nullptr) {
        *valid_flag_ = false;
    }
    if (validator_ == nullptr) {
        return;
    }
    if (const auto single = path.single_field()) {
        validator_->add(*single, code, message);
        return;
    }
    static constexpr std::size_t inline_capacity = 128;
    if (path.size_hint() <= inline_capacity) {
        std::array<char, inline_capacity> buffer;
        validator_->add(path.render_to(buffer), code, message);
        return;
    }
    if (!path_) {
        path_.emplace();
    }
    path.render(*path_);
    validator_->add(*path_, code, message);
}

}  // namespace ruvia

namespace ruvia::detail::model {

struct model_issue_sink_access final {
    [[nodiscard]] static ::ruvia::model_issue_sink boolean_sink(bool& valid_flag, const model_path& prefix) noexcept {
        return ::ruvia::model_issue_sink(nullptr, &valid_flag, prefix);
    }

    [[nodiscard]] static ::ruvia::model_issue_sink scoped(const ::ruvia::model_issue_sink& parent, const model_path& prefix) noexcept {
        return ::ruvia::model_issue_sink(parent.validator_, parent.valid_flag_, prefix);
    }
};

enum class parse_slot_state : std::uint8_t {
    absent,
    valid,
    invalid_type,
    duplicate,
    element_invalid,
};

template <typename... descriptor_types>
struct model_schema final {};

struct empty_model_tag final {};

struct model_access final {
    template <typename model_type>
    [[nodiscard]] static constexpr auto schema() noexcept {
        return typename std::remove_cvref_t<model_type>::ruvia_model_schema_type{};
    }

    template <typename model_type>
    [[nodiscard]] static constexpr auto model_validators() noexcept {
        return typename std::remove_cvref_t<model_type>::ruvia_model_validators_type{};
    }

    template <std::size_t index, typename model_type>
    [[nodiscard]] static decltype(auto) slot(model_type& value) noexcept {
        return value.fields_.template slot<index>();
    }

    template <typename... descriptor_types>
    [[nodiscard]] static constexpr std::size_t schema_field_count(model_schema<descriptor_types...>) noexcept {
        return sizeof...(descriptor_types);
    }

    template <typename model_type>
    [[nodiscard]] static constexpr std::size_t field_count() noexcept {
        return schema_field_count(schema<model_type>());
    }

    template <typename... descriptor_types>
    [[nodiscard]] static constexpr bool schema_has_default(model_schema<descriptor_types...>) noexcept {
        return (descriptor_types::options_type::has_default || ... || false);
    }

    template <typename model_type>
    [[nodiscard]] static constexpr bool has_default() noexcept {
        return schema_has_default(schema<model_type>());
    }

    template <typename model_type>
    [[nodiscard]] static model_type empty() noexcept(noexcept(model_type::make_empty())) {
        return model_type::make_empty();
    }
};

template <typename model_type, typename... descriptor_types, typename visitor_type, std::size_t... indices>
constexpr void visit_model_fields_impl(model_type& model, model_schema<descriptor_types...>, visitor_type& visitor, std::index_sequence<indices...>) {
    (([&] {
        auto slot = model_access::slot<indices>(model);
        visitor(descriptor_types{}, slot);
    }()),
        ...);
}

template <typename model_type, typename... descriptor_types, typename visitor_type>
constexpr void visit_model_fields_impl(model_type& model, model_schema<descriptor_types...> schema, visitor_type& visitor) {
    visit_model_fields_impl(model, schema, visitor, std::index_sequence_for<descriptor_types...>{});
}

template <typename model_type, typename... validator_option_types>
void run_model_level_validators(const model_type& model_value, const model_path& prefix, ::ruvia::model_issue_sink& sink, std::tuple<validator_option_types...>) {
    if constexpr (sizeof...(validator_option_types) > 0) {
        auto scoped = model_issue_sink_access::scoped(sink, prefix);
        (validator_option_types::invoke(model_value, scoped), ...);
    }
}

}  // namespace ruvia::detail::model

namespace ruvia {

// Visits every declared field in declaration order as `visitor(descriptor, slot)`. `descriptor` is the
// field's required_field / optional_field type; `slot` is the field storage, const for a const model.
template <ruvia_model model_type, typename visitor_type>
constexpr void visit_model_fields(model_type& model, visitor_type&& visitor) {
    detail::model::visit_model_fields_impl(model, detail::model::model_access::schema<model_type>(), visitor);
}

}  // namespace ruvia

namespace ruvia::detail {

// Stop schema inspection at a back edge; runtime traversal still visits every
// element of a recursive model whose schema can reach dynamic JSON.
template <typename model_type, typename... ancestors>
    requires is_model<model_type>
inline constexpr bool contains_borrowable_json<model_type, ancestors...> = [] {
    if constexpr ((std::same_as<model_type, ancestors> || ...)) {
        return false;
    } else {
        return []<typename... fields>(model::model_schema<fields...>) {
            return (contains_borrowable_json<typename fields::value_type, ancestors..., model_type> || ...);
        }(typename model_type::ruvia_model_schema_type{});
    }
}();

struct model_validation_access final {
    template <typename model_type>
    [[nodiscard]] static bool structure_valid(const model_type& model) {
        return structure_valid_impl<false>(model);
    }

    template <typename model_type>
    static void validate_model(const model_type& model_value, validator& validator_value) {
        model_issue_sink sink(validator_value);
        const model::model_path root;
        (void)validate_structure(model_value, root, sink);
        validate_field_rules(model_value, root, sink, true);
    }

    template <typename value_type>
    [[nodiscard]] static consteval bool contains_model() noexcept {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type> || is_tagged_variant<t_type>) {
            return true;
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type> || is_ruvia_map<t_type>) {
            return contains_model<typename ruvia_container_element_type<t_type>::type>();
        } else {
            return false;
        }
    }

    template <typename t_type>
    struct ruvia_container_element_type final {
        using type = typename t_type::value_type;
    };
    template <typename v_type>
    struct ruvia_container_element_type<map<v_type>> final {
        using type = v_type;
    };

    template <typename... descriptor_types>
    [[nodiscard]] static consteval bool schema_has_non_recursive_rules(model::model_schema<descriptor_types...>) noexcept {
        return ((descriptor_types::has_field_rules || has_non_recursive_rules<typename descriptor_types::value_type>()) || ... || false);
    }

    template <fixed_string tag_field, typename... tagged_types>
    [[nodiscard]] static consteval bool variant_has_non_recursive_rules(const tagged_variant<tag_field, tagged_types...>*) noexcept {
        return (has_non_recursive_rules<typename tagged_types::type>() || ... || false);
    }

    template <typename value_type>
    [[nodiscard]] static consteval bool has_non_recursive_rules() noexcept {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_ruvia_boxed_array<t_type>) {
            return true;
        } else if constexpr (is_model<t_type>) {
            return std::tuple_size_v<typename t_type::ruvia_model_validators_type> > 0 || schema_has_non_recursive_rules(typename t_type::ruvia_model_schema_type{});
        } else if constexpr (is_tagged_variant<t_type>) {
            return variant_has_non_recursive_rules(static_cast<const t_type*>(nullptr));
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_map<t_type>) {
            return has_non_recursive_rules<typename ruvia_container_element_type<t_type>::type>();
        } else {
            return false;
        }
    }

    template <typename value_type>
    [[nodiscard]] static bool validate_value(const value_type& value, validator& validator_value, bool allow_model_validators = true) {
        model_issue_sink sink(validator_value);
        const model::model_path root;
        const bool struct_ok = validate_value_structure(value, root, sink);
        if constexpr (has_non_recursive_rules<value_type>()) {
            validate_nested_field_rules(value, root, sink, allow_model_validators);
        }
        return struct_ok;
    }

    template <typename value_type>
    [[nodiscard]] static bool value_rules_valid(const value_type& value) {
        if constexpr (!has_non_recursive_rules<value_type>()) {
            return true;
        } else {
            bool valid = true;
            const model::model_path root;
            auto sink = model::model_issue_sink_access::boolean_sink(valid, root);
            validate_nested_field_rules(value, root, sink, true);
            return valid;
        }
    }

    template <typename value_type>
    [[nodiscard]] static bool value_structure_valid(const value_type& value) {
        return value_structure_valid_impl<false>(value);
    }

private:
    template <bool require_guaranteed, typename model_type>
    [[nodiscard]] static bool structure_valid_impl(const model_type& model) {
        bool valid = true;
        visit_model_fields(model, [&](const auto&, const auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            if constexpr (slot_type::required || (require_guaranteed && slot_type::guaranteed_value)) {
                if (!slot.has_value() && !(slot_type::nullable && slot.is_null())) {
                    valid = false;
                    return;
                }
            }
            if constexpr (contains_model<typename slot_type::value_type>()) {
                if (slot.has_value() && !value_structure_valid_impl<require_guaranteed>(*slot.value())) {
                    valid = false;
                }
            }
        });
        return valid;
    }

    template <bool require_guaranteed, typename value_type>
    [[nodiscard]] static bool value_structure_valid_impl(const value_type& value) {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type>) {
            return structure_valid_impl<require_guaranteed>(value);
        } else if constexpr (is_tagged_variant<t_type>) {
            return value.visit([](const auto& alt) {
                return structure_valid_impl<require_guaranteed>(alt);
            });
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
            using element_type = typename t_type::value_type;
            if constexpr (contains_model<element_type>()) {
                for (const auto& element : value) {
                    if (!value_structure_valid_impl<require_guaranteed>(element)) {
                        return false;
                    }
                }
            }
            return true;
        } else if constexpr (is_ruvia_map<t_type>) {
            using element_type = typename t_type::mapped_type;
            if constexpr (contains_model<element_type>()) {
                for (const auto& entry : value) {
                    if (!value_structure_valid_impl<require_guaranteed>(entry.value_)) {
                        return false;
                    }
                }
            }
            return true;
        } else {
            return true;
        }
    }
    template <typename model_type, typename sink_type>
    [[nodiscard]] static bool validate_structure(const model_type& model_value, const model::model_path& prefix, sink_type& sink) {
        bool valid = true;
        visit_model_fields(model_value, [&](const auto&, const auto& slot) {
            using slot_type = std::remove_cvref_t<decltype(slot)>;
            if constexpr (slot_type::required) {
                if (!slot.has_value() && !(slot_type::nullable && slot.is_null())) {
                    if (!slot.is_present()) {
                        const model::model_path path(prefix, slot.wire_name());
                        sink.add_at_path(path, "required", "is required");
                    }
                    valid = false;
                    return;
                }
            }
            if constexpr (contains_model<typename slot_type::value_type>()) {
                if (slot.has_value()) {
                    const model::model_path path(prefix, slot.wire_name());
                    if (!validate_value_structure(*slot.value(), path, sink)) {
                        valid = false;
                    }
                }
            }
        });
        return valid;
    }

    template <typename model_type, typename sink_type>
    static void validate_field_rules(const model_type& model_value, const model::model_path& prefix, sink_type& sink, bool allow_model_validators) {
        visit_model_fields(model_value, [&](const auto& descriptor, const auto& slot) {
            using descriptor_type = std::remove_cvref_t<decltype(descriptor)>;
            using value_type = typename descriptor_type::value_type;
            if constexpr (descriptor_type::has_field_rules || has_non_recursive_rules<value_type>()) {
                const model::model_path path(prefix, slot.wire_name());
                if constexpr (descriptor_type::has_field_rules) {
                    typename descriptor_type::rules_type{}.validate(slot.has_value(), slot.value(), path, sink);
                }
                if constexpr (has_non_recursive_rules<value_type>()) {
                    if (slot.has_value()) {
                        validate_nested_field_rules(*slot.value(), path, sink, allow_model_validators);
                    }
                }
            }
        });
        if constexpr (std::tuple_size_v<typename std::remove_cvref_t<model_type>::ruvia_model_validators_type> > 0) {
            if (allow_model_validators && structure_valid_impl<true>(model_value)) {
                model::run_model_level_validators(model_value, prefix, sink, model::model_access::model_validators<model_type>());
            }
        }
    }

    template <typename value_type, typename sink_type>
    [[nodiscard]] static bool validate_value_structure(const value_type& value, const model::model_path& path, sink_type& sink) {
        using t_type = std::remove_cvref_t<value_type>;
        if constexpr (is_model<t_type>) {
            return validate_structure(value, path, sink);
        } else if constexpr (is_tagged_variant<t_type>) {
            return value.visit([&](const auto& alt) {
                return validate_structure(alt, path, sink);
            });
        } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
            using element_type = typename t_type::value_type;
            bool valid = true;
            if constexpr (contains_model<element_type>()) {
                std::size_t index = 0;
                for (const auto& element : value) {
                    const model::model_path item_path(path, index++);
                    if (!validate_value_structure(element, item_path, sink)) {
                        valid = false;
                    }
                }
            }
            return valid;
        } else if constexpr (is_ruvia_map<t_type>) {
            using element_type = typename t_type::mapped_type;
            bool valid = true;
            if constexpr (contains_model<element_type>()) {
                for (const auto& entry : value) {
                    const model::model_path entry_path(path, entry.key_.view());
                    if (!validate_value_structure(entry.value_, entry_path, sink)) {
                        valid = false;
                    }
                }
            }
            return valid;
        } else {
            return true;
        }
    }

    template <typename value_type, typename sink_type>
    static void validate_nested_field_rules(const value_type& value, const model::model_path& path, sink_type& sink, bool allow_model_validators) {
        if constexpr (!has_non_recursive_rules<value_type>()) {
            return;
        } else {
            using t_type = std::remove_cvref_t<value_type>;
            if constexpr (is_model<t_type>) {
                validate_field_rules(value, path, sink, allow_model_validators);
            } else if constexpr (is_tagged_variant<t_type>) {
                value.visit([&](const auto& alt) {
                    validate_field_rules(alt, path, sink, allow_model_validators);
                });
            } else if constexpr (is_ruvia_array<t_type> || is_ruvia_boxed_array<t_type>) {
                using element_type = typename t_type::value_type;
                if constexpr (has_non_recursive_rules<element_type>()) {
                    std::size_t index = 0;
                    for (const auto& element : value) {
                        const model::model_path item_path(path, index++);
                        validate_nested_field_rules(element, item_path, sink, allow_model_validators);
                    }
                }
            } else if constexpr (is_ruvia_map<t_type>) {
                using element_type = typename t_type::mapped_type;
                if constexpr (has_non_recursive_rules<element_type>()) {
                    for (const auto& entry : value) {
                        const model::model_path entry_path(path, entry.key_.view());
                        validate_nested_field_rules(entry.value_, entry_path, sink, allow_model_validators);
                    }
                }
            }
        }
    }
};

}  // namespace ruvia::detail

namespace ruvia::detail::model {

template <typename... option_types>
class model_options final {
    static_assert((is_model_option<option_types>() && ... && true), "invalid model field option");
    static_assert(((is_default_rule<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_DEFAULT");
    static_assert(((is_initial_rule<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_INITIAL");
    static_assert(!(((is_default_rule<option_types>() || ... || false)) && ((is_initial_rule<option_types>() || ... || false))),
        "RUVIA_DEFAULT and RUVIA_INITIAL cannot be combined on the same model field");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_nullable> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_NULLABLE");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_omit_empty> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_OMIT_EMPTY");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_emit_null> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_EMIT_NULL");
    static_assert(!(((std::is_same_v<option_types, ::ruvia::field_omit_empty> || ... || false)) && ((std::is_same_v<option_types, ::ruvia::field_emit_null> || ... || false))),
        "RUVIA_OMIT_EMPTY and RUVIA_EMIT_NULL cannot be combined on the same model field");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_stringify_int64> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_STRINGIFY_INT64");
    static_assert(((std::is_same_v<option_types, ::ruvia::field_decimal_number> ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_DECIMAL_NUMBER");
    static_assert(((is_bytes_codec_option<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_BYTES_* codec");
    static_assert(((is_alias_option<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one RUVIA_ALIAS");
    static_assert(((is_wire_name_option<option_types>() ? 1 : 0) + ... + 0) <= 1, "a model field may have at most one field_wire_name");

    template <typename option_type>
    [[nodiscard]] static consteval bytes_encoding extract_bytes_encoding() noexcept {
        if constexpr (is_bytes_codec_option<option_type>()) {
            return option_type::encoding;
        }
        return bytes_encoding::base64;
    }

    [[nodiscard]] static consteval bytes_encoding resolve_bytes_encoding() noexcept {
        bytes_encoding resolved = bytes_encoding::base64;
        ((is_bytes_codec_option<option_types>() ? (resolved = extract_bytes_encoding<option_types>(), 0) : 0), ...);
        return resolved;
    }

public:
    static constexpr bool nullable = (std::is_same_v<option_types, ::ruvia::field_nullable> || ... || false);
    static constexpr bool has_initial = (is_initial_rule<option_types>() || ... || false);
    static constexpr bool has_default = (is_default_rule<option_types>() || ... || false);
    static constexpr bool has_bytes_codec = (is_bytes_codec_option<option_types>() || ... || false);
    static constexpr bytes_encoding binary_encoding = resolve_bytes_encoding();
    static constexpr bool stringify_int64 = (std::is_same_v<option_types, ::ruvia::field_stringify_int64> || ... || false);
    static constexpr bool decimal_number = (std::is_same_v<option_types, ::ruvia::field_decimal_number> || ... || false);

    [[nodiscard]] static constexpr bool emit_null() noexcept {
        return contains_option<::ruvia::field_emit_null>();
    }

    [[nodiscard]] static constexpr bool omit_empty() noexcept {
        return contains_option<::ruvia::field_omit_empty>();
    }

    [[nodiscard]] static constexpr bool matches_alias(std::string_view key, bool case_insensitive = false) noexcept {
        if constexpr (sizeof...(option_types) != 0) {
            return (match_one_alias<option_types>(key, case_insensitive) || ...);
        } else {
            (void)key;
            (void)case_insensitive;
            return false;
        }
    }

    template <typename visitor_type>
    static constexpr void for_each_alias(visitor_type&& visitor) {
        if constexpr (sizeof...(option_types) != 0) {
            (visit_one_alias<option_types>(visitor), ...);
        } else {
            (void)visitor;
        }
    }

    template <typename consumer_type>
    static void apply_default(consumer_type&& consume) {
        if constexpr (sizeof...(option_types) != 0) {
            (apply_default_option<option_types>(consume), ...);
        } else {
            (void)consume;
        }
    }

    template <typename consumer_type>
    static void apply_initial(consumer_type&& consume) {
        if constexpr (sizeof...(option_types) != 0) {
            (apply_initial_option<option_types>(consume), ...);
        } else {
            (void)consume;
        }
    }

private:
    template <typename option_type>
    [[nodiscard]] static constexpr bool contains_option() noexcept {
        return (std::is_same_v<std::remove_cvref_t<option_types>, option_type> || ... || false);
    }

    template <typename option_type>
    [[nodiscard]] static constexpr bool match_one_alias(std::string_view key, bool case_insensitive) noexcept {
        if constexpr (is_alias_option<option_type>()) {
            for (const auto alias : option_type::names) {
                if (case_insensitive ? http_ascii_equals_ignore_case(key, alias) : (key == alias)) {
                    return true;
                }
            }
        }
        return false;
    }

    template <typename option_type, typename visitor_type>
    static constexpr void visit_one_alias(visitor_type& visitor) {
        if constexpr (is_alias_option<option_type>()) {
            for (const auto alias : option_type::names) {
                visitor(alias);
            }
        }
    }

    template <typename option_type, typename consumer_type>
    static void apply_initial_option(consumer_type& consume) {
        if constexpr (is_initial_rule<option_type>()) {
            consume(option_type::value());
        } else {
            (void)consume;
        }
    }

    template <typename option_type, typename consumer_type>
    static void apply_default_option(consumer_type& consume) {
        if constexpr (is_default_rule<option_type>()) {
            consume(option_type::value());
        } else {
            (void)consume;
        }
    }
};

}  // namespace ruvia::detail::model

namespace ruvia {

template <typename t_type>
class field_value_view final {
public:
    constexpr field_value_view() noexcept = default;
    explicit constexpr field_value_view(const t_type* value) noexcept :
        value_(value) {}

    [[nodiscard]] constexpr bool has_value() const noexcept {
        return value_ != nullptr;
    }
    explicit constexpr operator bool() const noexcept {
        return value_ != nullptr;
    }
    [[nodiscard]] const t_type& operator*() const RUVIA_LIFETIMEBOUND {
        return value();
    }
    [[nodiscard]] const t_type* operator->() const noexcept RUVIA_LIFETIMEBOUND {
        return value_;
    }
    [[nodiscard]] const t_type& value() const RUVIA_LIFETIMEBOUND {
        if (value_ == nullptr) {
            throw std::bad_optional_access();
        }
        return *value_;
    }

    friend bool operator==(const field_value_view& left, const field_value_view& right) {
        if (left.has_value() != right.has_value()) {
            return false;
        }
        return !left.has_value() || *left.value_ == *right.value_;
    }
    friend bool operator==(const field_value_view& left, std::nullopt_t) noexcept {
        return !left.has_value();
    }

private:
    const t_type* value_{nullptr};
};

template <bool is_const, typename field_type, std::size_t field_count, std::size_t field_index>
class model_field_slot;

}  // namespace ruvia

namespace ruvia::detail::model {

template <typename field_value_type>
[[nodiscard]] field_value_type init_empty_raw_field() noexcept(detail::is_model<field_value_type> || detail::is_tagged_variant<field_value_type> || std::is_nothrow_default_constructible_v<field_value_type>) {
    if constexpr (detail::is_model<field_value_type> || detail::is_tagged_variant<field_value_type>) {
        return model_access::empty<field_value_type>();
    } else {
        return field_value_type{};
    }
}

template <typename field_type, typename value_type, typename store_type>
void store_field_value(value_type&& value, store_type&& store) {
    using raw_input_type = std::remove_cvref_t<value_type>;
    if constexpr (std::is_same_v<field_type, bool>) {
        static_assert(std::is_same_v<raw_input_type, bool>, "bool model fields require an exact bool value");
        store(static_cast<bool>(value));
    } else if constexpr (detail::is_model_integer<field_type>) {
        static_assert(detail::is_model_integer<raw_input_type>, "integer model fields require an integer value");
        store(detail::checked_model_integer<field_type>(value));
    } else if constexpr (detail::is_model_floating<field_type>) {
        if constexpr (std::is_floating_point_v<raw_input_type>) {
            store(detail::checked_model_float<field_type>(value));
        } else if constexpr (detail::is_model_integer<raw_input_type>) {
            store(static_cast<field_type>(value));
        } else {
            static_assert(detail::always_false<raw_input_type>, "floating-point model fields require an arithmetic value");
        }
    } else if constexpr (detail::is_ruvia_string<field_type> && std::is_same_v<raw_input_type, std::string> && std::is_rvalue_reference_v<value_type&&>) {
        field_type field;
        field.assign(std::forward<value_type>(value));
        store(std::move(field));
    } else if constexpr (detail::is_ruvia_string<field_type> && std::is_convertible_v<value_type&&, std::string_view> && !std::is_same_v<raw_input_type, field_type>) {
        field_type field;
        field.assign(std::string_view(std::forward<value_type>(value)));
        store(std::move(field));
    } else if constexpr (detail::is_ruvia_bytes<field_type> && !std::is_same_v<raw_input_type, field_type>) {
        field_type field;
        if constexpr (std::is_same_v<raw_input_type, std::vector<std::byte>> && std::is_rvalue_reference_v<value_type&&>) {
            field.assign(std::forward<value_type>(value));
        } else {
            field.assign(byte_view(std::forward<value_type>(value)));
        }
        store(std::move(field));
    } else if constexpr (detail::is_ruvia_uuid<field_type> && std::is_convertible_v<value_type&&, std::string_view>) {
        store(uuid(std::string_view(std::forward<value_type>(value))));
    } else if constexpr (detail::is_ruvia_decimal<field_type> && std::is_convertible_v<value_type&&, std::string_view>) {
        store(decimal(std::string_view(std::forward<value_type>(value))));
    } else if constexpr (detail::is_ruvia_decimal<field_type> && detail::is_model_integer<raw_input_type>) {
        store(decimal(value));
    } else {
        store(detail::clone_model_value(std::forward<value_type>(value)));
    }
}

template <std::size_t field_count>
struct model_bitsets final {
    std::bitset<field_count> present_{};
    std::bitset<field_count> state_{};

    friend bool operator==(const model_bitsets&, const model_bitsets&) noexcept = default;

    void reset() noexcept {
        present_.reset();
        state_.reset();
    }
};

template <>
struct model_bitsets<0> final {
    friend bool operator==(const model_bitsets&, const model_bitsets&) noexcept = default;

    void reset() noexcept {}
};

template <naming_convention model_naming, typename... descriptor_types>
class model_storage;

struct json_member_key_size_sink final {
    std::size_t size_{0};

    constexpr void push_back(char) noexcept {
        ++size_;
    }
    constexpr void append(std::string_view text) noexcept {
        size_ += text.size();
    }
};

template <std::size_t capacity>
struct json_member_key_buffer final {
    std::array<char, capacity> bytes_{};
    std::size_t size_{0};

    constexpr void push_back(char value) noexcept {
        bytes_[size_++] = value;
    }
    constexpr void append(std::string_view text) noexcept {
        for (const char value : text) {
            push_back(value);
        }
    }
};

template <fixed_string wire_name>
[[nodiscard]] consteval std::size_t json_member_key_size() {
    json_member_key_size_sink sink;
    return append_json_member_key(sink, wire_name.view()) ? sink.size_ : 0;
}

template <fixed_string wire_name>
[[nodiscard]] consteval std::array<char, json_member_key_size<wire_name>()> make_json_member_key() {
    json_member_key_buffer<json_member_key_size<wire_name>()> key;
    (void)append_json_member_key(key, wire_name.view());
    return key.bytes_;
}

template <typename field_value_type, bool is_required, typename options_type, fixed_string wire_name_value>
class model_field final {
    static_assert(std::is_empty_v<options_type>, "model field options must be stateless metadata");
    static_assert(json_member_key_size<wire_name_value>() != 0, "Ruvia model wire names must be well-formed UTF-8");
    static_assert(!(is_required && options_type::has_default), "RUVIA_DEFAULT applies only to a missing optional field; declare it with RUVIA_OPTIONAL_FIELD");
    static_assert(!options_type::stringify_int64 || std::is_same_v<field_value_type, std::int64_t> || std::is_same_v<field_value_type, std::uint64_t>, "RUVIA_STRINGIFY_INT64 requires std::int64_t or std::uint64_t");
    static_assert(!options_type::decimal_number || detail::is_ruvia_decimal<field_value_type>, "RUVIA_DECIMAL_NUMBER requires ruvia::decimal");
    static_assert(!options_type::has_bytes_codec || detail::is_ruvia_bytes<field_value_type> || (detail::is_ruvia_array<field_value_type> && [] {
        if constexpr (detail::is_ruvia_array<field_value_type>) {
            return detail::is_ruvia_bytes<typename field_value_type::value_type>;
        }
        return false;
    }()),
        "RUVIA_BYTES_* requires ruvia::bytes or ruvia::array<ruvia::bytes>");

public:
    using value_type = field_value_type;
    using field_options_type = options_type;
    static constexpr bool required = is_required;
    static constexpr bool nullable = options_type::nullable;
    static constexpr bool raw_storage = is_required && !options_type::nullable;
    static constexpr bool guaranteed_value = (is_required || options_type::has_default) && !options_type::nullable;
    static constexpr bytes_encoding binary_encoding = options_type::binary_encoding;
    static constexpr bool stringify_int64 = options_type::stringify_int64;
    static constexpr bool decimal_number = options_type::decimal_number;
    using storage_value_type = std::conditional_t<raw_storage, field_value_type, std::optional<field_value_type>>;

    model_field() noexcept(detail::is_model<field_value_type> || detail::is_tagged_variant<field_value_type> || std::is_nothrow_default_constructible_v<field_value_type>)
        requires(raw_storage)
        :
        value_(init_empty_raw_field<field_value_type>()) {}

    constexpr model_field() noexcept
        requires(!raw_storage)
    = default;

    model_field(const model_field&) = delete;
    model_field& operator=(const model_field&) = delete;
    model_field(model_field&&) noexcept = default;
    model_field& operator=(model_field&&) = default;
    ~model_field() = default;

    [[nodiscard]] static constexpr std::string_view wire_name() noexcept {
        return wire_name_value.view();
    }

    [[nodiscard]] static constexpr bool matches_wire_or_alias(std::string_view key, bool case_insensitive = false) noexcept {
        if (case_insensitive ? http_ascii_equals_ignore_case(key, wire_name_value.view()) : (key == wire_name_value.view())) {
            return true;
        }
        return options_type::matches_alias(key, case_insensitive);
    }

    [[nodiscard]] static constexpr std::string_view json_member_key(bool leading_comma) noexcept {
        const std::string_view key(json_member_key_.data(), json_member_key_.size());
        return leading_comma ? key : key.substr(1);
    }

    [[nodiscard]] static constexpr bool emit_null() noexcept {
        return options_type::emit_null();
    }

    [[nodiscard]] static constexpr bool omit_empty() noexcept {
        return options_type::omit_empty();
    }

private:
    template <naming_convention, typename...>
    friend class model_storage;
    template <bool, typename, std::size_t, std::size_t>
    friend class ::ruvia::model_field_slot;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(detail::model_move_guard::can_own<field_value_type>)
    {
        if constexpr (raw_storage) {
            return detail::model_move_guard::owns(value_, address);
        } else {
            return value_ && detail::model_move_guard::owns(*value_, address);
        }
    }

    static constexpr auto json_member_key_ = make_json_member_key<wire_name_value>();
    storage_value_type value_{};
};

}  // namespace ruvia::detail::model

namespace ruvia {

template <bool is_const, typename field_type, std::size_t field_count, std::size_t field_index>
class model_field_slot final {
    using field_ref_type = std::conditional_t<is_const, const field_type&, field_type&>;
    using bitsets_ref_type = std::conditional_t<is_const, const detail::model::model_bitsets<field_count>&, detail::model::model_bitsets<field_count>&>;

public:
    using value_type = typename field_type::value_type;
    using field_options_type = typename field_type::field_options_type;
    static constexpr std::size_t index = field_index;
    static constexpr bool required = field_type::required;
    static constexpr bool nullable = field_type::nullable;
    static constexpr bool raw_storage = field_type::raw_storage;
    static constexpr bool guaranteed_value = field_type::guaranteed_value;
    static constexpr bytes_encoding binary_encoding = field_type::binary_encoding;
    static constexpr bool stringify_int64 = field_type::stringify_int64;
    static constexpr bool decimal_number = field_type::decimal_number;

    model_field_slot(field_ref_type field, bitsets_ref_type bitsets) noexcept :
        field_(field),
        bitsets_(bitsets) {}

    [[nodiscard]] static constexpr std::string_view wire_name() noexcept {
        return field_type::wire_name();
    }

    [[nodiscard]] static constexpr bool matches_wire_or_alias(std::string_view key, bool case_insensitive = false) noexcept {
        return field_type::matches_wire_or_alias(key, case_insensitive);
    }

    [[nodiscard]] static constexpr std::string_view json_member_key(bool leading_comma) noexcept {
        return field_type::json_member_key(leading_comma);
    }

    [[nodiscard]] bool is_present() const noexcept {
        return bitsets_.present_[field_index];
    }

    [[nodiscard]] bool is_null() const noexcept {
        if constexpr (nullable) {
            return bitsets_.state_[field_index];
        } else {
            return false;
        }
    }

    [[nodiscard]] bool has_value() const noexcept {
        if constexpr (raw_storage) {
            return bitsets_.state_[field_index];
        } else {
            return field_.value_.has_value();
        }
    }

    [[nodiscard]] decltype(auto) value() const& noexcept {
        if constexpr (raw_storage) {
            return field_value_view<value_type>(has_value() ? std::addressof(field_.value_) : nullptr);
        } else {
            return (field_.value_);
        }
    }
    void value() const&& = delete;

    [[nodiscard]] const value_type& direct_value() const& {
        if constexpr (raw_storage) {
            if (!has_value()) {
                throw std::logic_error("model field has no value");
            }
            return field_.value_;
        } else {
            if (!field_.value_) {
                throw std::logic_error("model field has no value");
            }
            return *field_.value_;
        }
    }
    void direct_value() const&& = delete;

    [[nodiscard]] value_type& ensure() &
        requires(!is_const && !detail::is_ruvia_json_value<value_type>)
    {
        if constexpr (raw_storage) {
            if (!has_value()) {
                field_.value_ = value_type{};
                bitsets_.state_[field_index] = true;
            }
            return field_.value_;
        } else {
            if (!field_.value_) {
                field_.value_.emplace();
            }
            if constexpr (nullable) {
                bitsets_.state_[field_index] = false;
            }
            return *field_.value_;
        }
    }
    value_type& ensure() &&
        requires(!is_const && !detail::is_ruvia_json_value<value_type>)
    = delete;

    template <typename input_type>
        requires(!is_const)
    void assign(input_type&& input) {
        if constexpr (std::is_null_pointer_v<std::remove_cvref_t<input_type>>) {
            static_assert(nullable, "setting null requires RUVIA_NULLABLE");
            assign_null();
        } else {
            if constexpr (detail::is_ruvia_json_value<input_type>) {
                if (input.is_null()) {
                    if constexpr (nullable) {
                        assign_null();
                        return;
                    } else {
                        throw std::invalid_argument("setting JSON null requires RUVIA_NULLABLE");
                    }
                }
            }
            if constexpr (!std::is_lvalue_reference_v<input_type> && !std::is_const_v<input_type> &&
                detail::adopts_model_argument<value_type, input_type>) {
                detail::model_move_guard::reject_owned(input, std::addressof(field_));
            }
            detail::model::store_field_value<value_type>(std::forward<input_type>(input), [this](value_type&& converted) {
                if constexpr (raw_storage) {
                    field_.value_ = std::move(converted);
                    bitsets_.state_[field_index] = true;
                } else {
                    field_.value_.emplace(std::move(converted));
                    if constexpr (nullable) {
                        bitsets_.state_[field_index] = false;
                    }
                }
            });
        }
    }

    void set_null() noexcept
        requires(!is_const && nullable)
    {
        assign_null();
    }

    void reset() noexcept
        requires(!is_const)
    {
        if constexpr (raw_storage) {
            bitsets_.state_[field_index] = false;
            field_.value_ = detail::model::init_empty_raw_field<value_type>();
        } else {
            field_.value_.reset();
            if constexpr (nullable) {
                bitsets_.state_[field_index] = false;
            }
        }
    }

    void apply_initial()
        requires(!is_const)
    {
        field_options_type::apply_initial([this]<typename input_type>(input_type&& value) {
            this->assign(std::forward<input_type>(value));
        });
    }

    void apply_default()
        requires(!is_const)
    {
        if constexpr (field_options_type::has_default) {
            if (is_present() || has_value() || is_null()) {
                return;
            }
            field_options_type::apply_default([this]<typename input_type>(input_type&& value) {
                this->assign(std::forward<input_type>(value));
            });
        }
    }

    [[nodiscard]] static constexpr bool emit_null() noexcept {
        return field_type::emit_null();
    }

    [[nodiscard]] static constexpr bool omit_empty() noexcept {
        return field_type::omit_empty();
    }

    void mark_present() noexcept
        requires(!is_const)
    {
        bitsets_.present_[field_index] = true;
    }

    void mark_present_without_value() noexcept
        requires(!is_const)
    {
        bitsets_.present_[field_index] = true;
        reset();
    }

    void mark_null() noexcept
        requires(!is_const && nullable)
    {
        bitsets_.present_[field_index] = true;
        assign_null();
    }

    void emplace_parsed(value_type&& parsed) noexcept(!raw_storage || std::is_nothrow_move_assignable_v<value_type>)
        requires(!is_const)
    {
        if constexpr (raw_storage) {
            field_.value_ = std::move(parsed);
            bitsets_.state_[field_index] = true;
        } else {
            field_.value_.emplace(std::move(parsed));
            if constexpr (nullable) {
                bitsets_.state_[field_index] = false;
            }
        }
        bitsets_.present_[field_index] = true;
    }

private:
    friend class detail::json_retention;

    void retain_json(detail::json_retention& retention)
        requires(!is_const)
    {
        if (has_value()) {
            if constexpr (raw_storage) {
                retention.visit(field_.value_);
            } else {
                retention.visit(*field_.value_);
            }
        }
    }

    void assign_null() noexcept
        requires(!is_const && nullable)
    {
        field_.value_.reset();
        bitsets_.state_[field_index] = true;
    }

    field_ref_type field_;
    bitsets_ref_type bitsets_;
};

}  // namespace ruvia

namespace ruvia::detail::model {

template <typename t_type>
using field_option_tuple_type = std::conditional_t<is_model_option<t_type>(), std::tuple<t_type>, std::tuple<>>;

template <typename t_type>
using field_rule_tuple_type = std::conditional_t<validation_rule<t_type>, std::tuple<t_type>, std::tuple<>>;

template <typename tuple_type>
struct tuple_model_options;

template <typename... ts_type>
struct tuple_model_options<std::tuple<ts_type...>> final {
    using type = model_options<ts_type...>;
};

template <typename tuple_type>
struct tuple_rules;

template <typename... ts_type>
struct tuple_rules<std::tuple<ts_type...>> final {
    using type = rules<ts_type...>;
};

template <fixed_string fallback>
[[nodiscard]] consteval auto resolve_field_wire_name() {
    return fallback;
}

template <fixed_string fallback, typename item_type, typename... rest_types>
[[nodiscard]] consteval auto resolve_field_wire_name() {
    if constexpr (is_wire_name_option<item_type>()) {
        return item_type::name;
    } else {
        return resolve_field_wire_name<fallback, rest_types...>();
    }
}

// Shared body of required_field / optional_field; all members are static schema metadata.
template <bool is_required, fixed_string field_source_name, typename field_value_type, typename... item_types>
struct field_descriptor {
    static_assert(((is_model_option<item_types>() || validation_rule<item_types>) && ... && true),
        "required_field/optional_field (RUVIA_REQUIRED_FIELD/RUVIA_OPTIONAL_FIELD) accept field options and validation rules");

    using value_type = field_value_type;
    using options_type = typename tuple_model_options<decltype(std::tuple_cat(std::tuple<>{}, std::declval<field_option_tuple_type<item_types>>()...))>::type;
    using rules_type = typename tuple_rules<decltype(std::tuple_cat(std::tuple<>{}, std::declval<field_rule_tuple_type<item_types>>()...))>::type;

    static constexpr auto source_name = field_source_name;
    static constexpr bool explicit_wire = (is_wire_name_option<item_types>() || ... || false);
    static constexpr auto wire_name = resolve_field_wire_name<field_source_name, item_types...>();

    template <naming_convention model_naming>
    static constexpr auto effective_wire_name_value = [] {
        if constexpr (explicit_wire) {
            return wire_name;
        } else {
            return ::ruvia::detail::apply_naming_convention<field_source_name, model_naming>();
        }
    }();

    template <naming_convention model_naming>
    using field_for_naming = model_field<field_value_type, is_required, options_type, effective_wire_name_value<model_naming>>;

    static constexpr bool required = is_required;
    static constexpr bool nullable = options_type::nullable;
    static constexpr bool guaranteed_value = (is_required || options_type::has_default) && !options_type::nullable;
    static constexpr bool has_field_rules = !std::is_same_v<rules_type, rules<>>;

    static_assert(!has_field_rules || !(detail::is_ruvia_json_value<field_value_type> || detail::is_ruvia_json_object<field_value_type>), "json_value/json_object are dynamic content, not typed field validation schemas");
};

template <typename item_type>
[[nodiscard]] constexpr bool is_field_descriptor() noexcept {
    return !is_model_level_option<item_type>() && requires { typename std::remove_cvref_t<item_type>::options_type; };
}

template <typename item_type>
using model_descriptor_tuple_type = std::conditional_t<is_field_descriptor<item_type>(), std::tuple<item_type>, std::tuple<>>;

template <typename item_type>
using model_validator_tuple_type = std::conditional_t<is_model_level_validate<item_type>(), std::tuple<item_type>, std::tuple<>>;

template <typename... item_types>
struct extract_model_schema;

template <typename tuple_type>
struct tuple_to_model_schema;
template <typename... descriptor_types>
struct tuple_to_model_schema<std::tuple<descriptor_types...>> final {
    using type = model_schema<descriptor_types...>;
};

template <typename... item_types>
struct extract_model_schema final {
    static_assert(((is_field_descriptor<item_types>() || is_model_level_option<item_types>()) && ... && true),
        "RUVIA_MODEL arguments must be field descriptors, RUVIA_MODEL_NAMING, or RUVIA_MODEL_VALIDATE");
    static_assert(((is_model_level_naming<item_types>() ? 1 : 0) + ... + 0) <= 1, "RUVIA_MODEL accepts at most one RUVIA_MODEL_NAMING");

    template <typename t_type>
    [[nodiscard]] static consteval naming_convention one_naming() noexcept {
        if constexpr (is_model_level_naming<t_type>()) {
            return t_type::convention;
        }
        return naming_convention::identity;
    }

    [[nodiscard]] static consteval naming_convention resolve_naming() noexcept {
        naming_convention resolved = naming_convention::identity;
        ((is_model_level_naming<item_types>() ? (resolved = one_naming<item_types>(), 0) : 0), ...);
        return resolved;
    }

    static constexpr naming_convention naming = resolve_naming();
    using descriptors_tuple = decltype(std::tuple_cat(std::tuple<>{}, std::declval<model_descriptor_tuple_type<item_types>>()...));
    using schema_type = typename tuple_to_model_schema<descriptors_tuple>::type;
    using validators_tuple = decltype(std::tuple_cat(std::tuple<>{}, std::declval<model_validator_tuple_type<item_types>>()...));
};

template <typename tuple_type, naming_convention naming>
struct make_model_storage_from_tuple;
template <naming_convention naming, typename... descriptor_types>
struct make_model_storage_from_tuple<std::tuple<descriptor_types...>, naming> final {
    using type = model_storage<naming, descriptor_types...>;
};

template <typename... descriptor_types>
consteval void validate_model_schema(model_schema<descriptor_types...>) {
    static_assert((detail::is_model_field<typename descriptor_types::value_type> && ...), "model fields must use Ruvia values or nested models");
}

template <fixed_string field, typename... descriptor_types>
[[nodiscard]] consteval std::size_t model_field_index() {
    static_assert((std::size_t{field == descriptor_types::source_name} + ... + 0) == 1, "unknown or duplicate Ruvia model field");
    const std::array<std::string_view, sizeof...(descriptor_types)> names{descriptor_types::source_name.view()...};
    return fixed_name_index(names, field.view());
}

template <typename... descriptor_types>
[[nodiscard]] consteval bool unique_model_field_names() {
    const std::array<std::string_view, sizeof...(descriptor_types)> names{descriptor_types::source_name.view()...};
    return fixed_names_distinct(names);
}

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval bool unique_model_wire_and_alias_names() {
    std::size_t total = 0;
    ((total += 1, descriptor_types::options_type::for_each_alias([&total](std::string_view) {
        ++total;
    })),
        ...);
    std::vector<std::string_view> all;
    all.reserve(total);
    bool valid_utf8 = true;
    ((all.push_back(descriptor_types::template effective_wire_name_value<model_naming>.view()),
         descriptor_types::options_type::for_each_alias([&](std::string_view alias) {
        if (alias.empty() || !is_valid_utf8(alias)) {
            valid_utf8 = false;
        }
        all.push_back(alias);
    })),
        ...);
    if (!valid_utf8) {
        return false;
    }
    for (std::size_t left = 0; left < all.size(); ++left) {
        for (std::size_t right = left + 1; right < all.size(); ++right) {
            if (all[left] == all[right]) {
                return false;
            }
        }
    }
    return true;
}

[[nodiscard]] constexpr std::uint64_t hash_model_wire_key(std::string_view key) noexcept {
    const std::size_t n = key.size();
    if (n == 0) {
        return 0;
    }
    const auto b0 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[0]));
    const auto b1 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n >> 1]));
    const auto b2 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[(n - 1) >> 1]));
    const auto b3 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n > 1 ? n - 2 : 0]));
    const auto b4 = static_cast<std::uint64_t>(static_cast<unsigned char>(key[n - 1]));
    std::uint64_t x = (static_cast<std::uint64_t>(n) << 40) | (b0 << 32) | (b1 << 24) | (b2 << 16) | (b3 << 8) | b4;
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return x;
}

struct model_wire_key_bucket final {
    std::string_view key_{};
    std::uint32_t tag_{0};
    std::uint16_t slot_index_{0xFFFFU};
};

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval std::size_t count_model_wire_keys() {
    std::size_t total = 0;
    ((total += 1, descriptor_types::options_type::for_each_alias([&total](std::string_view) {
        ++total;
    })),
        ...);
    return total;
}

template <naming_convention model_naming, typename... descriptor_types>
[[nodiscard]] consteval auto make_model_wire_key_table() {
    constexpr std::size_t total = count_model_wire_keys<model_naming, descriptor_types...>();
    constexpr std::size_t capacity = std::bit_ceil(total * 2 < 4 ? std::size_t{4} : total * 2);
    std::array<model_wire_key_bucket, capacity> table{};
    constexpr std::size_t mask = capacity - 1;
    const auto insert = [&](std::string_view key, std::uint16_t slot_index) {
        const std::uint64_t h = hash_model_wire_key(key);
        const auto tag = static_cast<std::uint32_t>(h >> 32);
        for (std::size_t idx = static_cast<std::size_t>(h) & mask;; idx = (idx + 1) & mask) {
            if (table[idx].slot_index_ == 0xFFFFU) {
                table[idx] = model_wire_key_bucket{key, tag, slot_index};
                return;
            }
        }
    };
    std::uint16_t current_slot = 0;
    (([&] {
        insert(descriptor_types::template effective_wire_name_value<model_naming>.view(), current_slot);
        descriptor_types::options_type::for_each_alias([&](std::string_view alias) {
            insert(alias, current_slot);
        });
        ++current_slot;
    }()),
        ...);
    return table;
}

template <naming_convention model_naming, typename... descriptor_types>
inline constexpr auto model_wire_key_table = make_model_wire_key_table<model_naming, descriptor_types...>();

template <std::size_t lo, std::size_t hi, typename model_type, typename visitor_type>
[[nodiscard]] bool dispatch_model_slot_index(std::size_t target, model_type& model, visitor_type& visitor) {
    if constexpr (hi - lo == 1) {
        auto slot = model_access::slot<lo>(model);
        return visitor(slot);
    } else if constexpr (hi - lo == 2) {
        if (target == lo) {
            auto slot = model_access::slot<lo>(model);
            return visitor(slot);
        }
        auto slot = model_access::slot<lo + 1>(model);
        return visitor(slot);
    } else if constexpr (hi - lo <= 8) {
        const auto visit_slot = [&]<std::size_t offset>() -> bool {
            if constexpr (offset < hi - lo) {
                auto slot = model_access::slot<lo + offset>(model);
                return visitor(slot);
            } else {
                return false;
            }
        };
        switch (target - lo) {
            case 0:
                return visit_slot.template operator()<0>();
            case 1:
                return visit_slot.template operator()<1>();
            case 2:
                return visit_slot.template operator()<2>();
            case 3:
                return visit_slot.template operator()<3>();
            case 4:
                return visit_slot.template operator()<4>();
            case 5:
                return visit_slot.template operator()<5>();
            case 6:
                return visit_slot.template operator()<6>();
            default:
                return visit_slot.template operator()<7>();
        }
    } else {
        constexpr std::size_t mid = lo + (hi - lo) / 2;
        return target < mid ? dispatch_model_slot_index<lo, mid>(target, model, visitor) : dispatch_model_slot_index<mid, hi>(target, model, visitor);
    }
}

template <typename model_type, typename... descriptor_types, typename visitor_type>
[[nodiscard]] bool visit_model_field_by_wire_name(model_type& model, model_schema<descriptor_types...>, std::string_view wire_name, bool& visit_result, visitor_type&& visitor) {
    if constexpr (sizeof...(descriptor_types) == 0) {
        return false;
    } else {
        constexpr auto naming = std::remove_cvref_t<model_type>::ruvia_model_naming;
        const auto& table = model_wire_key_table<naming, descriptor_types...>;
        constexpr std::size_t mask = std::tuple_size_v<std::remove_cvref_t<decltype(table)>> - 1;
        const std::uint64_t h = hash_model_wire_key(wire_name);
        const auto tag = static_cast<std::uint32_t>(h >> 32);
        for (std::size_t idx = static_cast<std::size_t>(h) & mask;; idx = (idx + 1) & mask) {
            const auto& bucket = table[idx];
            if (bucket.slot_index_ == 0xFFFFU) {
                return false;
            }
            if (bucket.tag_ == tag && bucket.key_ == wire_name) {
                auto& visitor_ref = visitor;
                visit_result = dispatch_model_slot_index<0, sizeof...(descriptor_types)>(bucket.slot_index_, model, visitor_ref);
                return true;
            }
        }
    }
}

template <naming_convention model_naming, typename... descriptor_types>
class model_storage final {
    using field_tuple = std::tuple<typename descriptor_types::template field_for_naming<model_naming>...>;
    static constexpr std::size_t field_count_value = sizeof...(descriptor_types);

public:
    static constexpr bool has_initial = (descriptor_types::options_type::has_initial || ... || false);
    static constexpr bool has_default = (descriptor_types::options_type::has_default || ... || false);

    model_storage() noexcept(std::is_nothrow_default_constructible_v<field_tuple>) {
        static_assert(unique_model_field_names<descriptor_types...>(), "Ruvia model source field names must be unique");
        static_assert(unique_model_wire_and_alias_names<model_naming, descriptor_types...>(), "Ruvia model wire and alias names must be unique and well-formed UTF-8");
    }

    model_storage(const model_storage&) = delete;
    model_storage& operator=(const model_storage&) = delete;

    model_storage(model_storage&& other) noexcept :
        fields_(std::move(other.fields_)),
        bitsets_(other.bitsets_) {
        reset_moved_fields(other);
    }

    friend bool operator==(const model_storage& left, const model_storage& right) {
        return fields_equal<0>(left, right);
    }

    model_storage& operator=(model_storage&& other) {
        if (this != &other) {
            detail::model_move_guard::reject_owned(other, this);
            if constexpr ((detail::contains_borrowable_json<typename descriptor_types::value_type> || ...)) {
                // Any source field may borrow storage owned by a different
                // destination field. Stage the entire tuple before replacing it.
                [&]<std::size_t... indices>(std::index_sequence<indices...>) {
                    detail::json_retention retention;
                    (retention.visit_slot(other.template slot<indices>()), ...);
                    retention.finish();
                }(std::index_sequence_for<descriptor_types...>{});
            }
            model_storage moved(std::move(other));
            fields_ = std::move(moved.fields_);
            bitsets_ = moved.bitsets_;
            moved.bitsets_.reset();
        }
        return *this;
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const& RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        const auto& stored = std::get<index>(fields_);
        if constexpr (slot_type::raw_storage) {
            if (!bitsets_.state_[index]) {
                throw std::logic_error("model field has no value");
            }
            return (stored.value_);
        } else if constexpr (slot_type::guaranteed_value) {
            if (!stored.value_) {
                throw std::logic_error("model field has no value");
            }
            return *stored.value_;
        } else {
            return (stored.value_);
        }
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] decltype(auto) optional() const& noexcept RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        const auto& stored = std::get<index>(fields_);
        if constexpr (slot_type::raw_storage) {
            using value_type = typename slot_type::value_type;
            return field_value_view<value_type>(bitsets_.state_[index] ? std::addressof(stored.value_) : nullptr);
        } else {
            return (stored.value_);
        }
    }

    template <fixed_string field>
    decltype(auto) optional() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] decltype(auto) take() && {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        using value_type = typename slot_type::value_type;
        auto& stored = std::get<index>(fields_);
        if constexpr (slot_type::raw_storage) {
            if (!bitsets_.state_[index]) {
                throw std::logic_error("model field has no value");
            }
            value_type taken(std::move(stored.value_));
            bitsets_.state_[index] = false;
            stored.value_ = init_empty_raw_field<value_type>();
            return taken;
        } else if constexpr (slot_type::guaranteed_value) {
            if (!stored.value_) {
                throw std::logic_error("model field has no value");
            }
            value_type taken(std::move(*stored.value_));
            stored.value_.reset();
            return taken;
        } else {
            if (!stored.value_) {
                slot<index>().reset();
                return std::optional<value_type>{};
            }
            std::optional<value_type> taken(std::move(*stored.value_));
            slot<index>().reset();
            return taken;
        }
    }

    template <fixed_string field>
    [[nodiscard]] bool is_present() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        return bitsets_.present_[index];
    }

    template <fixed_string field>
    [[nodiscard]] bool is_null() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        if constexpr (slot_type::nullable) {
            return bitsets_.state_[index];
        } else {
            return false;
        }
    }

    template <fixed_string field>
    [[nodiscard]] bool has_value() const noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        using slot_type = std::tuple_element_t<index, field_tuple>;
        if constexpr (slot_type::raw_storage) {
            return bitsets_.state_[index];
        } else {
            return std::get<index>(fields_).value_.has_value();
        }
    }

    template <fixed_string field, typename value_type>
    void set(value_type&& value) & {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        slot<index>().assign(std::forward<value_type>(value));
    }

    template <fixed_string field>
        requires(std::tuple_element_t<model_field_index<field, descriptor_types...>(), std::tuple<descriptor_types...>>::nullable)
    void set_null() & noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        slot<index>().set_null();
    }

    template <fixed_string field>
        requires requires(model_field_slot<false, std::tuple_element_t<model_field_index<field, descriptor_types...>(), field_tuple>, field_count_value, model_field_index<field, descriptor_types...>()>& s) { s.ensure(); }
    [[nodiscard]] decltype(auto) ensure() & RUVIA_LIFETIMEBOUND {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        auto slot_ref = slot<index>();
        return slot_ref.ensure();
    }

    template <fixed_string field>
        requires(!std::tuple_element_t<model_field_index<field, descriptor_types...>(), std::tuple<descriptor_types...>>::required)
    void reset() & noexcept {
        constexpr auto index = model_field_index<field, descriptor_types...>();
        slot<index>().reset();
    }

    template <std::size_t index>
    [[nodiscard]] auto slot() & noexcept {
        using field_type = std::tuple_element_t<index, field_tuple>;
        return model_field_slot<false, field_type, field_count_value, index>(std::get<index>(fields_), bitsets_);
    }

    template <std::size_t index>
    [[nodiscard]] auto slot() const& noexcept {
        using field_type = std::tuple_element_t<index, field_tuple>;
        return model_field_slot<true, field_type, field_count_value, index>(std::get<index>(fields_), bitsets_);
    }

    [[nodiscard]] model_storage clone_storage() const {
        model_storage copy;
        copy.bitsets_ = bitsets_;
        clone_fields<0>(copy);
        return copy;
    }

    void apply_initial() {
        apply_initial_impl(std::index_sequence_for<descriptor_types...>{});
    }

private:
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires((detail::model_move_guard::can_own<typename descriptor_types::value_type> || ...))
    {
        return std::apply([address](const auto&... field) {
            return (detail::model_move_guard::owns(field, address) || ... || false);
        }, fields_);
    }

    template <std::size_t index>
    [[nodiscard]] static bool fields_equal(const model_storage& left, const model_storage& right) {
        if constexpr (index == field_count_value) {
            (void)left;
            (void)right;
            return true;
        } else {
            using slot_type = std::tuple_element_t<index, field_tuple>;
            if constexpr (slot_type::raw_storage) {
                const bool left_has = left.bitsets_.state_[index];
                if (left_has != right.bitsets_.state_[index]) {
                    return false;
                }
                if (left_has && !(std::get<index>(left.fields_).value_ == std::get<index>(right.fields_).value_)) {
                    return false;
                }
            } else if constexpr (slot_type::nullable) {
                if (left.bitsets_.state_[index] != right.bitsets_.state_[index]) {
                    return false;
                }
                if (!(std::get<index>(left.fields_).value_ == std::get<index>(right.fields_).value_)) {
                    return false;
                }
            } else {
                if (!(std::get<index>(left.fields_).value_ == std::get<index>(right.fields_).value_)) {
                    return false;
                }
            }
            return fields_equal<index + 1>(left, right);
        }
    }

    template <std::size_t index>
    void clone_fields(model_storage& target) const {
        if constexpr (index < field_count_value) {
            using slot_type = std::tuple_element_t<index, field_tuple>;
            const auto& source_field = std::get<index>(fields_);
            auto& target_field = std::get<index>(target.fields_);
            if constexpr (slot_type::raw_storage) {
                if (bitsets_.state_[index]) {
                    target_field.value_ = detail::clone_model_value(source_field.value_);
                }
            } else {
                if (source_field.value_) {
                    target_field.value_.emplace(detail::clone_model_value(*source_field.value_));
                }
            }
            clone_fields<index + 1>(target);
        } else {
            (void)target;
        }
    }

    template <std::size_t... indices>
    void apply_initial_impl(std::index_sequence<indices...>) {
        (slot<indices>().apply_initial(), ...);
    }

    template <std::size_t index>
    static void reset_moved_field(model_storage& target) noexcept {
        using slot_type = std::tuple_element_t<index, field_tuple>;
        using value_type = typename slot_type::value_type;
        if constexpr (!slot_type::raw_storage) {
            std::get<index>(target.fields_).value_.reset();
        } else if constexpr (!detail::is_model<value_type>) {
            // A nested model's move constructor already reset its own fields.
            std::get<index>(target.fields_).value_ = init_empty_raw_field<value_type>();
        }
    }

    template <std::size_t... indices>
    static void reset_moved_fields_impl(model_storage& target, std::index_sequence<indices...>) noexcept {
        (reset_moved_field<indices>(target), ...);
    }

    static void reset_moved_fields(model_storage& target) noexcept {
        target.bitsets_.reset();
        reset_moved_fields_impl(target, std::index_sequence_for<descriptor_types...>{});
    }

    field_tuple fields_;
    [[no_unique_address]] model_bitsets<field_count_value> bitsets_{};
};

}  // namespace ruvia::detail::model

namespace ruvia {

template <bool is_required, fixed_string field_source_name, typename field_value_type, typename... item_types>
class field_descriptor {
    using base_type = detail::model::field_descriptor<is_required, field_source_name, field_value_type, item_types...>;

public:
    using value_type = typename base_type::value_type;
    using options_type = typename base_type::options_type;
    using rules_type = typename base_type::rules_type;

    static constexpr auto source_name = base_type::source_name;
    static constexpr bool explicit_wire = base_type::explicit_wire;
    static constexpr auto wire_name = base_type::wire_name;

    template <naming_convention model_naming>
    static constexpr auto effective_wire_name_value = base_type::template effective_wire_name_value<model_naming>;

    template <naming_convention model_naming>
    using field_for_naming = typename base_type::template field_for_naming<model_naming>;

    static constexpr bool required = base_type::required;
    static constexpr bool nullable = base_type::nullable;
    static constexpr bool guaranteed_value = base_type::guaranteed_value;
    static constexpr bool has_field_rules = base_type::has_field_rules;
};

template <fixed_string field_name, typename field_value_type, typename... item_types>
struct required_field final : field_descriptor<true, field_name, field_value_type, item_types...> {};

template <fixed_string field_name, typename field_value_type, typename... item_types>
struct optional_field final : field_descriptor<false, field_name, field_value_type, item_types...> {};

// CRTP schema host behind RUVIA_MODEL: declare `struct name final : model_base<name, items...> {};`
// where items are required_field / optional_field descriptors and model-level options. The derived
// type adds no data members or constructors so it stays an aggregate over this base.
template <typename derived_type, typename... item_types>
class model_base {
    using extracted_type = detail::model::extract_model_schema<item_types...>;
    using storage_type = typename detail::model::make_model_storage_from_tuple<typename extracted_type::descriptors_tuple, extracted_type::naming>::type;

public:
    static constexpr naming_convention ruvia_model_naming = extracted_type::naming;
    using ruvia_model_schema_type = typename extracted_type::schema_type;
    using ruvia_model_validators_type = typename extracted_type::validators_tuple;

    model_base() noexcept(!storage_type::has_initial && std::is_nothrow_default_constructible_v<storage_type>) {
        check_schema();
        if constexpr (storage_type::has_initial) {
            fields_.apply_initial();
        }
    }

    model_base(const model_base&) = delete;
    model_base& operator=(const model_base&) = delete;
    model_base(model_base&&) noexcept = default;
    model_base& operator=(model_base&&) = default;
    ~model_base() = default;

    [[nodiscard]] derived_type clone() const {
        return from_storage(fields_.clone_storage());
    }

    // A defaulted comparison would look up field operators while recursive
    // alternatives may still be incomplete. Defer that lookup until use.
    friend bool operator==(const model_base& left, const model_base& right) {
        return left.fields_ == right.fields_;
    }

    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const& RUVIA_LIFETIMEBOUND {
        return fields_.template get<field>();
    }
    template <fixed_string field>
    [[nodiscard]] decltype(auto) get() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] decltype(auto) optional() const& noexcept RUVIA_LIFETIMEBOUND {
        return fields_.template optional<field>();
    }
    template <fixed_string field>
    decltype(auto) optional() const&& = delete;

    template <fixed_string field>
    [[nodiscard]] decltype(auto) take() && {
        return std::move(fields_).template take<field>();
    }

    template <fixed_string field>
    [[nodiscard]] bool is_present() const noexcept {
        return fields_.template is_present<field>();
    }

    template <fixed_string field>
    [[nodiscard]] bool is_null() const noexcept {
        return fields_.template is_null<field>();
    }

    template <fixed_string field>
    [[nodiscard]] bool has_value() const noexcept {
        return fields_.template has_value<field>();
    }

    template <fixed_string field, typename value_type>
    derived_type& set(value_type&& value) & RUVIA_LIFETIMEBOUND {
        fields_.template set<field>(std::forward<value_type>(value));
        return static_cast<derived_type&>(*this);
    }
    template <fixed_string field, typename value_type>
    derived_type& set(value_type&&) && = delete;

    template <fixed_string field>
        requires requires(storage_type& storage) { storage.template set_null<field>(); }
    derived_type& set_null() & noexcept RUVIA_LIFETIMEBOUND {
        fields_.template set_null<field>();
        return static_cast<derived_type&>(*this);
    }
    template <fixed_string field>
        requires requires(storage_type& storage) { storage.template set_null<field>(); }
    derived_type& set_null() && = delete;

    template <fixed_string field>
        requires requires(storage_type& storage) { storage.template ensure<field>(); }
    [[nodiscard]] decltype(auto) ensure() & RUVIA_LIFETIMEBOUND {
        return fields_.template ensure<field>();
    }
    template <fixed_string field>
        requires requires(storage_type& storage) { storage.template ensure<field>(); }
    [[nodiscard]] decltype(auto) ensure() && = delete;

    template <fixed_string field>
        requires requires(storage_type& storage) { storage.template reset<field>(); }
    derived_type& reset() & noexcept RUVIA_LIFETIMEBOUND {
        fields_.template reset<field>();
        return static_cast<derived_type&>(*this);
    }
    template <fixed_string field>
        requires requires(storage_type& storage) { storage.template reset<field>(); }
    derived_type& reset() && = delete;

private:
    friend struct detail::model::model_access;
    friend struct detail::model_move_guard;

    [[nodiscard]] bool owns_model_address(const void* address) const noexcept
        requires(detail::model_move_guard::can_own<storage_type>)
    {
        return detail::model_move_guard::owns(fields_, address);
    }

    explicit model_base(detail::model::empty_model_tag) noexcept(std::is_nothrow_default_constructible_v<storage_type>) {
        check_schema();
    }

    explicit model_base(storage_type&& fields) noexcept :
        fields_(std::move(fields)) {}

    // Deferred to member bodies: the derived type and recursive field types are complete only there.
    static void check_schema() noexcept {
        static_assert(std::is_base_of_v<model_base, derived_type> && std::is_aggregate_v<derived_type> && sizeof(derived_type) == sizeof(model_base),
            "model_base requires `struct name final : model_base<name, ...> {};` without data members or constructors");
        detail::model::validate_model_schema(ruvia_model_schema_type{});
    }

    [[nodiscard]] static derived_type make_empty() noexcept(std::is_nothrow_default_constructible_v<storage_type>) {
        return derived_type{model_base(detail::model::empty_model_tag{})};
    }

    [[nodiscard]] static derived_type from_storage(storage_type&& fields) {
        return derived_type{model_base(std::move(fields))};
    }

    storage_type fields_;
};

template <ruvia_model model_type>
void validate_model(const model_type& model, validator& out) {
    detail::model_validation_access::validate_model(model, out);
}

namespace detail {

[[nodiscard]] model_parse_error make_model_validation_error(bool structure_valid, std::vector<validation_issue>&& issues);

template <typename t_type>
[[nodiscard]] tl::expected<t_type, model_parse_error> finish_model_parse(t_type&& value, std::vector<validation_issue>&& parse_issues, bool force_invalid_format) {
    validator checks;
    const bool allow_model_validators = !force_invalid_format && parse_issues.empty();
    bool structure_valid = allow_model_validators;
    if constexpr (model_validation_access::contains_model<t_type>()) {
        if (!model_validation_access::validate_value(value, checks, allow_model_validators)) {
            structure_valid = false;
        }
    }
    checks.prepend_issues(std::move(parse_issues));
    if (!checks.ok()) {
        return tl::unexpected(make_model_validation_error(structure_valid, std::move(checks).take_issues()));
    }
    return std::move(value);
}

}  // namespace detail

}  // namespace ruvia

// Field options & codecs.
#define RUVIA_DEFAULT(value)      \
    ::ruvia::field_default<[]() { \
        return value;             \
    }>
#define RUVIA_INITIAL(value)      \
    ::ruvia::field_initial<[]() { \
        return value;             \
    }>
#define RUVIA_NULLABLE ::ruvia::field_nullable
#define RUVIA_OMIT_EMPTY ::ruvia::field_omit_empty
#define RUVIA_EMIT_NULL ::ruvia::field_emit_null
#define RUVIA_STRINGIFY_INT64 ::ruvia::field_stringify_int64
#define RUVIA_DECIMAL_NUMBER ::ruvia::field_decimal_number
#define RUVIA_BYTES_BASE64 ::ruvia::field_bytes_encoding<::ruvia::bytes_encoding::base64>
#define RUVIA_BYTES_BASE64URL ::ruvia::field_bytes_encoding<::ruvia::bytes_encoding::base64url>
#define RUVIA_BYTES_HEX ::ruvia::field_bytes_encoding<::ruvia::bytes_encoding::hex>
#define RUVIA_ALIAS(...) ::ruvia::field_aliases<__VA_ARGS__>

// Model-level options inside RUVIA_MODEL(...).
#define RUVIA_MODEL_NAMING(convention) ::ruvia::model_naming_option<convention>
#define RUVIA_MODEL_VALIDATE(fn)                                        \
    ::ruvia::model_validate_option<                                     \
        [](const auto& ruvia_model_self, auto& ruvia_model_validator) { \
        (fn)(ruvia_model_self, ruvia_model_validator);                  \
    }>

// Field declarations.
#define RUVIA_REQUIRED_FIELD(field, type, ...) ::ruvia::required_field<::ruvia::fixed_string{#field}, type __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_REQUIRED_FIELD_NAME(wire_name, field, type, ...) ::ruvia::required_field<::ruvia::fixed_string{#field}, type, ::ruvia::field_wire_name<::ruvia::fixed_string{wire_name}> __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_OPTIONAL_FIELD(field, type, ...) ::ruvia::optional_field<::ruvia::fixed_string{#field}, type __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_OPTIONAL_FIELD_NAME(wire_name, field, type, ...) ::ruvia::optional_field<::ruvia::fixed_string{#field}, type, ::ruvia::field_wire_name<::ruvia::fixed_string{wire_name}> __VA_OPT__(, ) __VA_ARGS__>

#define RUVIA_MODEL(t_type, ...) \
    struct t_type final : ::ruvia::model_base<t_type __VA_OPT__(, ) __VA_ARGS__> {}

// Validation rule macros.
#define RUVIA_MIN(value, message) ::ruvia::min_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX(value, message) ::ruvia::max_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_GT(value, message) ::ruvia::gt_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_LT(value, message) ::ruvia::lt_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MIN_BYTES(value, message) ::ruvia::min_bytes_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX_BYTES(value, message) ::ruvia::max_bytes_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MIN_CHARS(value, message) ::ruvia::min_chars_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_MAX_CHARS(value, message) ::ruvia::max_chars_rule<value, ::ruvia::fixed_string{message}>
#define RUVIA_NOT_EMPTY(message) ::ruvia::not_empty_rule<::ruvia::fixed_string{message}>
#define RUVIA_UUID(message) ::ruvia::uuid_rule<::ruvia::fixed_string{message}>
#define RUVIA_ONE_OF(message, ...) ::ruvia::one_of_rule<::ruvia::fixed_string{message} __VA_OPT__(, ) __VA_ARGS__>
#define RUVIA_EMAIL(message) ::ruvia::email_rule<::ruvia::fixed_string{message}>
#define RUVIA_PATTERN(pattern, message) ::ruvia::pattern_rule<pattern, ::ruvia::fixed_string{message}>
#define RUVIA_CUSTOM(predicate, message) ::ruvia::custom_rule<predicate, ::ruvia::fixed_string{message}>
#define RUVIA_EACH(...) ::ruvia::each_rule<__VA_ARGS__>
